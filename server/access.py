"""Доступ к календарю и API при размещении на публичном адресе."""
from base64 import b64decode
from binascii import Error as Base64Error
from dataclasses import dataclass
from hmac import compare_digest
import os
import re
from urllib.parse import urlsplit

from fastapi import Request
from fastapi.responses import JSONResponse


SAFE_METHODS = {"GET", "HEAD", "OPTIONS"}
DEVICE_ROUTES = {("POST", "/voice"), ("GET", "/display/tasks.bin")}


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


def require_access(request: Request, settings: AccessSettings):
    method = request.method
    if method in {"GET", "HEAD"} and request.url.path == "/health":
        return None

    scheme, _, value = request.headers.get("authorization", "").partition(" ")
    if scheme.lower() == "bearer":
        if compare_digest(value.encode("utf-8"), settings.device_token.encode("ascii")) and device_route(request):
            return None
        return JSONResponse({"detail": "Доступ устройству запрещён."}, status_code=403)

    if scheme.lower() != "basic" or not web_login_matches(value, settings.web_password):
        return JSONResponse(
            {"detail": "Войдите в календарь."}, status_code=401,
            headers={"WWW-Authenticate": 'Basic realm="Voice Planner", charset="UTF-8"'},
        )
    if method not in SAFE_METHODS and request.headers.get("origin") != settings.origin:
        return JSONResponse({"detail": "Откройте календарь по его HTTPS-адресу."}, status_code=403)
    return None
