"""Страница входа в веб-календарь."""
from fastapi.responses import HTMLResponse


SIGN_OUT_FORM = (
    '<form method="post" action="/logout">'
    '<button class="button" type="submit">Выйти</button></form>'
)


def login_page(error=False):
    message = (
        '<p class="error" id="login-error" role="alert">Проверь логин и пароль.</p>'
        if error else ""
    )
    return HTMLResponse(
        LOGIN_HTML.replace("<!-- error -->", message),
        status_code=401 if error else 200,
        headers={"Content-Security-Policy": "default-src 'none'; style-src 'unsafe-inline'; "
                 "form-action 'self'; base-uri 'none'; frame-ancestors 'none'"},
    )


LOGIN_HTML = """<!doctype html>
<html lang="ru">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <meta name="theme-color" content="#f5f5ee">
  <title>Вход в календарь · Голосовой планировщик</title>
  <style>
    :root {
      color-scheme: light;
      font: 16px/1.5 "Segoe UI", system-ui, sans-serif;
      --paper: #fffefa;
      --ink: #1d2921;
      --muted: #56655a;
      --brand: #234f39;
      --line: #dedfd4;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0;
      min-height: 100svh;
      display: grid;
      place-items: center;
      padding: 24px;
      color: var(--ink);
      background: radial-gradient(ellipse at 18% 0%, #e4ecdf, transparent 52%), #f5f5ee;
    }
    main {
      width: min(100%, 400px);
      padding: clamp(24px, 7vw, 42px);
      border: 1px solid var(--line);
      border-radius: 22px;
      background: var(--paper);
      box-shadow: 0 16px 48px #24362813;
    }
    .brand {
      display: flex;
      align-items: center;
      gap: 12px;
      color: var(--brand);
      font-size: .88rem;
      font-weight: 700;
    }
    .mark {
      display: grid;
      grid-auto-flow: column;
      place-content: center;
      align-items: center;
      gap: 3px;
      width: 40px;
      height: 40px;
      flex: 0 0 40px;
      border-radius: 12px;
      color: #fffefa;
      background: var(--brand);
    }
    .mark i { width: 2px; height: 7px; background: currentColor; border-radius: 2px; }
    .mark i:nth-child(even) { height: 12px; }
    .mark i:nth-child(3) { height: 18px; }
    h1 { margin: 25px 0 20px; font-size: clamp(1.7rem, 6vw, 2.25rem); letter-spacing: -.04em; line-height: 1.12; }
    form { display: grid; gap: 16px; }
    label { display: grid; gap: 6px; color: var(--muted); font-size: .875rem; font-weight: 650; }
    input, button { font: inherit; }
    input {
      width: 100%;
      min-height: 46px;
      padding: 10px 12px;
      color: var(--ink);
      background: var(--paper);
      border: 1px solid #c9cfc5;
      border-radius: 9px;
      font-size: 1rem;
      font-weight: 400;
    }
    button {
      min-height: 46px;
      margin-top: 3px;
      padding: 10px 16px;
      border: 1px solid var(--brand);
      border-radius: 9px;
      background: var(--brand);
      color: #fff;
      font-weight: 700;
      cursor: pointer;
    }
    button:hover { background: #193d2b; }
    :focus-visible { outline: 2px solid #47795a; outline-offset: 3px; }
    .error {
      margin: 0 0 16px;
      padding: 9px 12px;
      border: 1px solid #efd6d2;
      border-radius: 9px;
      color: #87382e;
      background: #fbefed;
      font-size: .875rem;
    }
  </style>
</head>
<body>
  <main>
    <div class="brand">
      <span class="mark" aria-hidden="true"><i></i><i></i><i></i><i></i><i></i></span>
      <span>Голосовой планировщик</span>
    </div>
    <h1>Вход в календарь</h1>
    <!-- error -->
    <form method="post" action="/login">
      <label>Логин
        <input name="username" value="planner" autocomplete="username" autocapitalize="none" spellcheck="false" required>
      </label>
      <label>Пароль
        <input name="password" type="password" autocomplete="current-password" required>
      </label>
      <button type="submit">Войти</button>
    </form>
  </main>
</body>
</html>
"""
