"""Приём WAV от ESP32. Запуск: py -m uvicorn main:app --host 0.0.0.0 --port 8000."""
from contextlib import asynccontextmanager
from datetime import datetime
from pathlib import Path
from uuid import uuid4
import io
import json
import os
import sqlite3
import wave

import asyncio
import hashlib
import re
from fastapi import FastAPI, HTTPException, Request, Response, Query
from fastapi.responses import FileResponse, HTMLResponse
from fastapi.staticfiles import StaticFiles
from access import has_web_session, load_access_settings, require_access
from calendar_login import SIGN_OUT_FORM
from cloud import load_settings, YandexCloud
from planner import MOSCOW, Planner
from display_table import ROWS_PER_PAGE, render_answer, render_table, render_task_catalog
from job_worker import process_jobs
from task_models import CalendarStatus, CalendarTaskDetails

BASE_DIR = Path(__file__).resolve().parent
WEB_DIR = BASE_DIR / "web"
DATA_DIR = Path(os.environ.get("PLANNER_DATA_DIR") or BASE_DIR).expanduser()
RECORDINGS_DIR = DATA_DIR / "recordings"
planner = Planner(DATA_DIR)
access_settings = load_access_settings()
cloud_settings = load_settings()
cloud = YandexCloud(cloud_settings)

MAX_BODY_BYTES = 1_000_000  # WAV 30 с, mono, PCM16, 16 кГц = 960044 байта.


def init_db():
    with planner.connect() as connection:
        connection.execute("""
            CREATE TABLE IF NOT EXISTS tasks (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                task TEXT NOT NULL,
                time TEXT,
                created_at TEXT NOT NULL
            )
        """)


@asynccontextmanager
async def lifespan(app):
    planner.base.mkdir(parents=True, exist_ok=True)
    init_db()
    RECORDINGS_DIR.mkdir(parents=True, exist_ok=True)
    planner.initialize()

    worker = asyncio.create_task(process_jobs(planner, cloud, cloud_settings.configured))
    app.state.worker = worker
    try:
        yield
    finally:
        worker.cancel()
        try:
            await worker
        except asyncio.CancelledError:
            pass


app = FastAPI(lifespan=lifespan)
app.mount("/web", StaticFiles(directory=WEB_DIR), name="web")


if access_settings:
    @app.middleware("http")
    async def protect_hosted_planner(request: Request, call_next):
        rejection = await require_access(request, access_settings)
        response = rejection if rejection is not None else await call_next(request)
        response.headers["Cache-Control"] = "private, no-store"
        response.headers["X-Frame-Options"] = "DENY"
        return response


@app.get("/", include_in_schema=False)
def calendar_page(request: Request):
    if access_settings and has_web_session(request, access_settings):
        page = (WEB_DIR / "index.html").read_text(encoding="utf-8")
        return HTMLResponse(page.replace("<!-- sign-out -->", SIGN_OUT_FORM))
    return FileResponse(WEB_DIR / "index.html", headers={"Cache-Control": "no-cache"})


@app.get("/api/calendar")
def calendar_data(response: Response):
    snapshot = planner.snapshot(include_task_versions=True)
    tasks = snapshot["tasks"] + [task for task in snapshot["archived_tasks"] if task["status"] == "done"]
    response.headers["Cache-Control"] = "no-store"
    return {"today": datetime.now(MOSCOW).date().isoformat(), "tasks": tasks}


@app.post("/api/calendar/tasks", status_code=201)
def create_calendar_task(details: CalendarTaskDetails):
    planner.create_calendar_task(details)
    return Response(status_code=201)


@app.put("/api/calendar/tasks/{task_id}", status_code=204)
def edit_calendar_task(task_id: str, details: CalendarTaskDetails, version: int = Query(ge=0, le=2**63 - 1)):
    if not planner.edit_calendar_task(task_id, version, details):
        raise HTTPException(409, "Дело уже изменилось. Откройте его заново.")
    return Response(status_code=204)


@app.patch("/api/calendar/tasks/{task_id}/status", status_code=204)
def set_calendar_task_status(task_id: str, change: CalendarStatus, version: int = Query(ge=0, le=2**63 - 1)):
    if not planner.set_calendar_task_status(task_id, version, change.status):
        raise HTTPException(409, "Дело уже изменилось. Обновите календарь.")
    return Response(status_code=204)


@app.get("/health")
def health():
    if access_settings:
        return {"status": "ok"}
    return {"status": "ok", "audio": "WAV PCM16 mono 16000 Hz",
            "cloud_configured": cloud_settings.configured,
            "worker_running": hasattr(app.state, "worker") and not app.state.worker.done()}


async def read_limited_body(request):
    body = bytearray()
    async for chunk in request.stream():
        if len(body) + len(chunk) > MAX_BODY_BYTES:
            raise HTTPException(413, "Запись слишком большая: максимум 30 секунд.")
        body.extend(chunk)
    return bytes(body)


def validate_wav(body):
    try:
        with wave.open(io.BytesIO(body), "rb") as audio:
            if (audio.getnchannels(), audio.getsampwidth(), audio.getframerate(), audio.getcomptype()) != (1, 2, 16000, "NONE"):
                raise HTTPException(400, "Нужен WAV: PCM16, mono, 16000 Hz.")
            frames = audio.getnframes()
            if frames < 3200 or frames > 480000:
                raise HTTPException(400, "Длительность записи должна быть от 0.2 до 30 секунд.")
            if len(audio.readframes(frames)) != frames * 2:
                raise HTTPException(400, "Неполный WAV: аудиоданные обрезаны.")
            return frames / 16000
    except (wave.Error, EOFError, ValueError) as error:
        raise HTTPException(400, "Некорректный WAV.") from error


@app.post("/voice")
async def voice(request: Request):
    content_type = request.headers.get("content-type", "").split(";")[0].strip().lower()
    if content_type not in {"audio/wav", "audio/x-wav", "application/json"}:
        raise HTTPException(415, "Отправляй WAV в теле POST с Content-Type: audio/wav.")
    body = await read_limited_body(request)
    # Сохраняем совместимость со старым скетчем: JSON -> таблица tasks.
    if content_type == "application/json":
        try:
            data = json.loads(body)
        except (ValueError, UnicodeError) as error:
            raise HTTPException(400, "Некорректный JSON.") from error
        if not isinstance(data, dict):
            raise HTTPException(400, "Ожидается JSON-объект.")
        task = data.get("task", "")
        task_time = data.get("time")
        if not isinstance(task, str) or (task_time is not None and not isinstance(task_time, str)):
            raise HTTPException(400, "task и time должны быть строками.")
        with planner.connect() as connection:
            connection.execute(
                "INSERT INTO tasks (task, time, created_at) VALUES (?, ?, ?)",
                (task, task_time, datetime.now().isoformat()),
            )
        return {"status": "ok", "received": data}

    seconds = validate_wav(body)
    recording_id = request.headers.get("x-recording-id")
    digest = hashlib.sha256(body).hexdigest()
    if recording_id:
        if not re.fullmatch(r"[A-Za-z0-9-]{1,80}", recording_id):
            raise HTTPException(400, "Неверный X-Recording-Id.")
        previous = planner.find_recording(recording_id)
        if previous:
            if previous["body_hash"] != digest:
                raise HTTPException(409, "Этот X-Recording-Id уже использован для другой записи.")
            return {"status": "ok", "file": previous["file"], "seconds": seconds, "bytes": len(body),
                    "job_id": previous["id"], "processing": previous["state"]}

    name = datetime.now().strftime("%Y%m%d_%H%M%S_") + uuid4().hex[:12] + ".wav"
    target = RECORDINGS_DIR / name
    with target.open("xb") as output:
        output.write(body)
    print(f"Получена запись: {target}, {seconds:.2f} с", flush=True)
    job = planner.create_job(name, cloud_settings.configured, digest, recording_id)
    return {"status": "ok", "file": name, "seconds": seconds, "bytes": len(body),
            "job_id": job["id"], "processing": job["state"]}


@app.get("/tasks")
def tasks():
    with planner.connect() as connection:
        connection.row_factory = sqlite3.Row
        rows = connection.execute("SELECT * FROM tasks ORDER BY id DESC LIMIT 10").fetchall()
    return {"tasks": [dict(row) for row in rows]}


@app.get("/jobs")
def jobs():
    return {"jobs": planner.recent_jobs()}


@app.get("/jobs/{job_id}")
def job_status(job_id: str, compact: bool = False):
    job = planner.job(job_id)
    if job is None:
        raise HTTPException(404, "Запись не найдена.")
    if compact:
        status = {"id": job["id"], "state": job["state"], "error": job["error"]}
        if job["state"] == "done" and (job["result"] or {}).get("answer"):
            status["has_answer"] = True
        return status
    return job


@app.get("/jobs/{job_id}/answer.bin")
def answer_frame(job_id: str):
    job = planner.job(job_id)
    answer = (job["result"] or {}).get("answer") if job and job["state"] == "done" else None
    if not answer:
        raise HTTPException(404, "Ответ не найден.")
    try:
        return Response(render_answer(answer), media_type="application/octet-stream")
    except RuntimeError as error:
        raise HTTPException(503, str(error)) from None


@app.post("/jobs/{job_id}/retry")
def retry_job(job_id: str):
    if planner.job(job_id) is None:
        raise HTTPException(404, "Запись не найдена.")
    if not cloud_settings.configured:
        raise HTTPException(409, "Сначала настрой облачный ключ и перезапусти сервер.")
    return planner.retry(job_id)


@app.get("/planner.json")
def planner_json():
    return planner.snapshot()


@app.get("/display/frame.bin")
def display_frame(page: int = Query(default=0, ge=0, le=9999),
                  selected: int | None = Query(default=None, ge=0)):
    snapshot = planner.snapshot(include_task_versions=selected is not None)
    try:
        image, metadata = render_table(snapshot, page, selected)
    except RuntimeError as error:
        raise HTTPException(503, str(error)) from None
    data = image.tobytes()
    revision = hashlib.sha256(data)
    headers = {
        "X-Page": str(metadata["page"]), "X-Pages": str(metadata["pages"]),
        "X-Task-Count": str(metadata["count"]),
        "X-First-Task-Index": str(metadata["page"] * ROWS_PER_PAGE),
    }
    if "selected_index" in metadata:
        task = snapshot["tasks"][metadata["selected_index"]]
        headers.update({"X-Selected-Index": str(metadata["selected_index"]),
                        "X-Selected-Task": task["id"], "X-Task-Version": str(task["event_version"])})
        revision.update(f"{task['id']}:{task['event_version']}".encode("ascii"))
    headers["X-Frame-Revision"] = revision.hexdigest()[:16]
    return Response(data, media_type="application/octet-stream", headers=headers)


@app.get("/display/tasks.bin")
def display_tasks(request: Request):
    snapshot = planner.snapshot(include_task_versions=True)
    current_time = datetime.now(MOSCOW)
    today = current_time.date().isoformat()
    tasks = [task for task in snapshot["tasks"] if not task["due_date"] or task["due_date"] >= today]
    needs_clarification = bool(snapshot["clarifications"])
    revision = hashlib.sha256(json.dumps([tasks, needs_clarification], sort_keys=True).encode()).hexdigest()
    headers = {"ETag": f'"vpl3-{revision}"', "Cache-Control": "no-cache",
               "X-Planner-Time": str(int(current_time.timestamp()))}
    if request.headers.get("if-none-match") == headers["ETag"]:
        return Response(status_code=304, headers=headers)
    try:
        data = render_task_catalog(tasks, needs_clarification)
    except RuntimeError as error:
        raise HTTPException(503, str(error)) from None
    return Response(data, media_type="application/octet-stream", headers=headers)


@app.delete("/planner/tasks/{task_id}", status_code=204)
def delete_selected_task(task_id: str, version: int = Query(ge=0, le=2**63 - 1),
                         accept_deleted: bool = False):
    if not re.fullmatch(r"[0-9a-f]{32}", task_id):
        raise HTTPException(400, "Некорректный идентификатор дела.")
    if not planner.delete_selected(task_id, version, accept_deleted):
        raise HTTPException(409, "Список изменился. Выберите дело заново.")
    return Response(status_code=204)
