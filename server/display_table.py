"""Таблица с кириллицей: сервер готовит 1-битный кадр, ESP32 принимает готовые пиксели."""
from pathlib import Path
from datetime import date
import os
import struct
from PIL import Image, ImageDraw, ImageFont
from task_models import strip_duplicate_time

WIDTH, HEIGHT = 184, 384
ROWS_PER_PAGE = 7
HEADER_HEIGHT, ROW_HEIGHT = 41, 47
TABLE_BOTTOM = HEADER_HEIGHT + ROWS_PER_PAGE * ROW_HEIGHT - 1
EPOCH = date(1970, 1, 1)


def get_font(size):
    choices = [os.environ.get("PLANNER_FONT", ""), "C:/Windows/Fonts/arial.ttf",
               "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"]
    for name in choices:
        if name and Path(name).is_file():
            return ImageFont.truetype(name, size)
    raise RuntimeError("Не найден шрифт с кириллицей. Укажи PLANNER_FONT.")


def wrap_text(draw, text, font, width, lines=3):
    text = " ".join(text.split())
    result = []
    remaining = text
    for index in range(lines):
        if not remaining:
            break
        candidate = ""
        for char in remaining:
            if draw.textlength(candidate + char, font=font) > width:
                break
            candidate += char
        if len(candidate) < len(remaining):
            split = candidate.rfind(" ")
            if split > 0:
                candidate = candidate[:split]
        if not candidate:
            candidate = remaining[:1]
        remaining = remaining[len(candidate):].lstrip()
        if index == lines - 1 and remaining:
            while candidate and draw.textlength(candidate + "…", font=font) > width:
                candidate = candidate[:-1]
            candidate += "…"
        result.append(candidate)
    return result


def draw_header(draw, small, heading, selecting):
    draw.text((5, 3), "РЕЖИМ УДАЛЕНИЯ" if selecting else "ПЛАНИРОВЩИК", font=heading, fill=0)
    draw.text((5, 25), "Дата", font=small, fill=0)
    draw.text((38, 25), "Время", font=small, fill=0)
    draw.text((76, 25), "Дело", font=small, fill=0)
    draw.line((0, 40, WIDTH - 1, 40), fill=0)


def draw_task_row(draw, task, y, font, small, highlighted=False):
    ink = int(highlighted)
    if highlighted:
        draw.rectangle((0, y - 2, WIDTH - 1, y + ROW_HEIGHT - 4), fill=0)
    date = task["due_date"]
    date_label = date[8:10] + "." + date[5:7] if date else "—"
    draw.text((2, y), date_label, font=small, fill=ink)
    if date:
        draw.text((2, y + 13), date[:4], font=small, fill=ink)
    draw.text((37, y), task["due_time"] or "—", font=small, fill=ink)
    marker = "? " if task["needs_clarification"] else ("! " if task["priority"] == "high" else "")
    title = strip_duplicate_time(task["title"], task["due_time"])
    for line, text in enumerate(wrap_text(draw, marker + title, font, 106)):
        draw.text((76, y + line * 13), text, font=font, fill=ink)
    draw.line((0, y + ROW_HEIGHT - 3, WIDTH - 1, y + ROW_HEIGHT - 3), fill=0)


def render_task_catalog(tasks, needs_clarification=False):
    font, small, heading = get_font(11), get_font(10), get_font(15)
    # VPL3: после ID и версии записан день срока (LE32, дни с 1970-01-01, 0 без срока).
    data = bytearray(struct.pack("<4sII", b"VPL3", len(tasks), int(needs_clarification)))
    for selecting in (False, True):
        header = Image.new("1", (WIDTH, HEADER_HEIGHT), 1)
        draw_header(ImageDraw.Draw(header), small, heading, selecting)
        data.extend(header.tobytes())
    for task in tasks:
        row = Image.new("1", (WIDTH, ROW_HEIGHT), 1)
        draw = ImageDraw.Draw(row)
        draw_task_row(draw, task, 2, font, small)
        for x in (0, 34, 73, WIDTH - 1):
            draw.line((x, 0, x, ROW_HEIGHT - 1), fill=0)
        day = (date.fromisoformat(task["due_date"]) - EPOCH).days if task["due_date"] else 0
        data.extend(struct.pack("<32sQI", task["id"].encode("ascii"), task["event_version"], max(0, day)))
        data.extend(row.tobytes())
    return bytes(data)


def render_answer(answer):
    image = Image.new("1", (WIDTH, HEIGHT), 1)
    draw = ImageDraw.Draw(image)
    heading, font = get_font(19), get_font(15)
    draw.text((10, 9), "АЛИСА", font=heading, fill=0)
    draw.line((10, 38, WIDTH - 11, 38), fill=0)
    for row, line in enumerate(wrap_text(draw, answer, font, WIDTH - 20, lines=16)):
        draw.text((10, 49 + row * 20), line, font=font, fill=0)
    return image.tobytes()


def render_table(snapshot, page=0, selected=None):
    tasks = snapshot["tasks"]
    pages = max(1, (len(tasks) + ROWS_PER_PAGE - 1) // ROWS_PER_PAGE)
    page = min(max(0, page), pages - 1)
    selected_index = None
    if selected is not None and tasks:
        selected_index = min(selected, len(tasks) - 1)
        page = selected_index // ROWS_PER_PAGE
    image = Image.new("1", (WIDTH, HEIGHT), 1)
    draw = ImageDraw.Draw(image)
    font, small, heading = get_font(11), get_font(10), get_font(15)
    draw_header(draw, small, heading, selected is not None)
    shown = tasks[page * ROWS_PER_PAGE:(page + 1) * ROWS_PER_PAGE]
    for index, task in enumerate(shown):
        y = HEADER_HEIGHT + 2 + index * ROW_HEIGHT
        highlighted = page * ROWS_PER_PAGE + index == selected_index
        draw_task_row(draw, task, y, font, small, highlighted)
    if not shown:
        draw.text((12, 85), "Задач пока нет", font=font, fill=0)
    for index in range(len(shown), ROWS_PER_PAGE):
        y = HEADER_HEIGHT + (index + 1) * ROW_HEIGHT - 1
        draw.line((0, y, WIDTH - 1, y), fill=0)
    for x in (0, 34, 73, WIDTH - 1):
        draw.line((x, 40, x, TABLE_BOTTOM), fill=0)
    draw.text((3, 372), f"{page + 1}/{pages}", font=small, fill=0)
    if snapshot.get("clarifications"):
        draw.text((45, 372), "? Уточните название или дату", font=small, fill=0)
    # Pillow mode 1: 1 = белый, старший бит слева, как кадровый буфер ESP32.
    metadata = {"page": page, "pages": pages, "count": len(tasks)}
    if selected_index is not None:
        metadata["selected_index"] = selected_index
    return image, metadata
