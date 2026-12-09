"""Доступ к календарю и API при размещении на публичном адресе."""
from base64 import b64decode
from binascii import Error as Base64Error
from dataclasses import dataclass
from hmac import compare_digest, digest
import os
import re
from secrets import token_urlsafe
from time import time
from urllib.parse import parse_qs, urlsplit

from fastapi import Request
from fastapi.responses import JSONResponse, RedirectResponse, Response
from starlette.requests import ClientDisconnect

from calendar_login import login_page


SAFE_METHODS = {"GET", "HEAD", "OPTIONS"}
DEVICE_ROUTES = {("POST", "/voice"), ("GET", "/display/tasks.bin")}
SESSION_COOKIE = "__Host-voice_planner"
SESSION_SECONDS = 12 * 60 * 60
MAX_LOGIN_BYTES = 4096


@dataclass(frozen=True)
class AccessSettings:
    origin: str
    web_password: str
    device_token: str


def load_access_settings():
    origin = os.environ.get("PLANNER_PUBLIC_URL", "").strip().rstrip("/")
    password = os.environ.get("PLANNER_WEB_PASSWORD", "")
    token = os.environ.get("PLANNER_DEVICE_TOKEN", "")
    if not any((origin, password, token, os.environ.get("PLANNER_REQUIRE_AUTH"))):
        return None

    url = urlsplit(origin)
    if url.scheme != "https" or not url.hostname or url.username or url.password or url.path or url.query or url.fragment:
        raise ValueError("PLANNER_PUBLIC_URL должен быть HTTPS-адресом сайта без пути.")
    if not password or not re.fullmatch(r"[A-Za-z0-9_-]+", token) or password == token:
        raise ValueError("Задайте разные PLANNER_WEB_PASSWORD и PLANNER_DEVICE_TOKEN (токен в формате base64url).")
    return AccessSettings(origin, password, token)


def device_route(request):
    method, path = request.method, request.url.path
    if (method, path) in DEVICE_ROUTES:
        return True
    if method == "GET" and re.fullmatch(r"/jobs/[0-9a-f]{32}", path):
        return request.query_params.get("compact") == "true"
    if method == "GET" and re.fullmatch(r"/jobs/[0-9a-f]{32}/answer\.bin", path):
        return True
    return method == "DELETE" and bool(re.fullmatch(r"/planner/tasks/[0-9a-f]{32}", path))


def web_login_matches(value, password):
    try:
        supplied = b64decode(value, validate=True)
    except (ValueError, Base64Error):
        return False
    return compare_digest(supplied, ("planner:" + password).encode("utf-8"))


def session_signature(value, settings):
    message = f"calendar-session\n{settings.origin}\n{settings.web_password}\n{value}"
    return digest(settings.device_token.encode("ascii"), message.encode("utf-8"), "sha256").hex()


def has_web_session(request, settings):
    cookie = request.cookies.get(SESSION_COOKIE, "")
    match = re.fullmatch(r"(\d{1,12}\.[A-Za-z0-9_-]{32})\.([0-9a-f]{64})", cookie, flags=re.ASCII)
    if not match:
        return False
    value, signature = match.groups()
    return int(value.split(".", 1)[0]) > int(time()) and compare_digest(
        signature, session_signature(value, settings)
    )


async def sign_in(request, settings):
    if request.headers.get("content-type", "").split(";", 1)[0].strip().lower() != "application/x-www-form-urlencoded":
        return Response(status_code=415)
    body = bytearray()
    try:
        async for chunk in request.stream():
            if len(body) + len(chunk) > MAX_LOGIN_BYTES:
                return Response(status_code=413)
            body.extend(chunk)
        fields = parse_qs(body.decode("utf-8"), max_num_fields=4, errors="strict", keep_blank_values=True)
    except (ValueError, ClientDisconnect):
        return login_page(error=True)

    passwords = fields.get("password", [])
    if fields.get("username") != ["planner"] or len(passwords) != 1 or not compare_digest(
        passwords[0].encode("utf-8"), settings.web_password.encode("utf-8")
    ):
        return login_page(error=True)

    value = f"{int(time()) + SESSION_SECONDS}.{token_urlsafe(24)}"
    response = RedirectResponse("/", status_code=303)
    response.set_cookie(SESSION_COOKIE, f"{value}.{session_signature(value, settings)}",
                        max_age=SESSION_SECONDS, secure=True, httponly=True, samesite="lax")
    return response


async def require_access(request: Request, settings: AccessSettings):
    method = request.method
    path = request.url.path
    if method in {"GET", "HEAD"} and path == "/health":
        return None

    scheme, _, value = request.headers.get("authorization", "").partition(" ")
    if scheme.lower() == "bearer":
        if compare_digest(value.encode("utf-8"), settings.device_token.encode("ascii")) and device_route(request):
            return None
        return JSONResponse({"detail": "Доступ устройству запрещён."}, status_code=403)

    if path == "/login" and method in {"GET", "HEAD"}:
        return login_page()
    if method == "POST" and path in {"/login", "/logout"}:
        if request.headers.get("origin") != settings.origin:
            return JSONResponse({"detail": "Откройте календарь по его HTTPS-адресу."}, status_code=403)
        if path == "/login":
            return await sign_in(request, settings)
        response = RedirectResponse("/login", status_code=303)
        response.delete_cookie(SESSION_COOKIE, secure=True, httponly=True, samesite="lax")
        return response

    browser_request = request.headers.get("sec-fetch-mode") is not None
    wants_calendar = path == "/" and method in {"GET", "HEAD"} and "text/html" in request.headers.get("accept", "")
    session = has_web_session(request, settings)
    basic = not (browser_request or wants_calendar) and scheme.lower() == "basic" and web_login_matches(
        value, settings.web_password
    )
    if not (session or basic):
        if wants_calendar:
            return RedirectResponse("/login", status_code=303)
        return JSONResponse(
            {"detail": "Войдите в календарь."}, status_code=401,
            headers={} if browser_request else {"WWW-Authenticate": 'Basic realm="Voice Planner", charset="UTF-8"'},
        )
    if method not in SAFE_METHODS and request.headers.get("origin") != settings.origin:
        return JSONResponse({"detail": "Откройте календарь по его HTTPS-адресу."}, status_code=403)
    return None
