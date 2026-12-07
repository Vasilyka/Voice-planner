# Размещение на alwaysdata Free

Календарь, FastAPI и SQLite работают в одном аккаунте alwaysdata. Бесплатный тариф предназначен для личных проектов, выделяет 1 ГБ для файлов и базы и даёт HTTPS-адрес вида `<аккаунт>.alwaysdata.net`. Диск общий для приложения, Python-пакетов, базы и аудиозаписей. [Условия тарифа](https://www.alwaysdata.com/en/offers/).

## Установка на хостинге

1. Создай аккаунт на плане [Free](https://www.alwaysdata.com/en/offers/) и подключись по [SSH](https://help.alwaysdata.com/en/docs/web-hosting/remote-access/ssh/).
2. Загрузи актуальный проект в `$HOME/voice-planner` через Git или SFTP. Для запуска нужны исходники из `server/`, включая `web/`, и файл `server/start_hosted.sh`. Если часть изменений ещё находится только на ноутбуке, проверь, что она тоже попала на хостинг. Установи зависимости в виртуальное окружение через SSH.

   ```sh
   mkdir -p "$HOME/.venvs" "$HOME/.config" "$HOME/voice-planner-data"
   PYTHON_VERSION=3.14 python -m venv "$HOME/.venvs/voice-planner"
   "$HOME/.venvs/voice-planner/bin/python" -m pip install --no-cache-dir \
     -r "$HOME/voice-planner/server/requirements.txt"
   ```

3. Создай файл `$HOME/.config/voice-planner.env`. Подставь точный HTTPS-адрес и две разные случайные строки для пароля и токена. Команда `python -c 'from secrets import token_urlsafe; print(token_urlsafe(32))'` генерирует одну такую строку. Ключи Yandex нужны только для голосового ввода.

   ```sh
   PLANNER_PUBLIC_URL='https://your-account.alwaysdata.net'
   PLANNER_WEB_PASSWORD=''
   PLANNER_DEVICE_TOKEN=''
   YANDEX_API_KEY=''
   YANDEX_FOLDER_ID=''
   ```

   Если голос пока не нужен, оставь обе переменные Yandex пустыми. Ограничь доступ к файлу командой `chmod 600 "$HOME/.config/voice-planner.env"`. Пароли, ключи и базу храни вне каталога исходников.

4. В панели alwaysdata открой **Web → Sites** и создай сайт типа **User program** с адресом `<аккаунт>.alwaysdata.net`. Если этот адрес уже назначен сайту по умолчанию, измени его настройки. В поле **Command** укажи эту команду. Хостинг передаст IP и порт в переменных окружения. [Настройка ASGI на alwaysdata](https://help.alwaysdata.com/en/docs/web-hosting/languages/python/configuration/#asgi-deployment).

   ```sh
   sh "$HOME/voice-planner/server/start_hosted.sh"
   ```

5. В разделе **SSL** включи [перенаправление HTTP на HTTPS](https://help.alwaysdata.com/en/docs/web-hosting/sites/ssl-tls/redirect-http-to-https/) и проверь HTTPS-адрес. Браузер попросит логин `planner` и пароль из `PLANNER_WEB_PASSWORD`. Маршрут `/health` возвращает статус запуска. Для экрана ESP32 на сервере нужен шрифт с кириллицей. Если DejaVu Sans отсутствует на хостинге, загрузи [DejaVuSans.ttf](https://dejavu-fonts.github.io/Download.html) рядом с базой и добавь в файл настроек строку `PLANNER_FONT="$HOME/voice-planner-data/DejaVuSans.ttf"`.

Хостинг может останавливать процесс при простое. Следующий запрос запускает его снова, а файлы остаются на диске. Настройка **Idle time** находится в расширенных параметрах сайта. [Поведение сайтов при простое](https://help.alwaysdata.com/en/docs/web-hosting/sites/misc/#idle-time).

## Перенос дел и подключение ESP32

Перед переключением останови локальный сервер, когда закончится обработка текущих записей. Загрузи копию `server/tasks.db` и при необходимости папку `server/recordings` в `$HOME/voice-planner-data`. Если облачный сайт уже запущен, сначала останови его в панели и сохрани резервную копию его базы. После загрузки файлов запусти сайт снова.

В локальном `firmware/voice_planner/secrets.h` оставь настройки Wi‑Fi, обнови `serverUrl` до `https://<аккаунт>.alwaysdata.net/voice` и добавь параметры HTTPS по образцу из `secrets.example.h`. Токен берётся из `PLANNER_DEVICE_TOKEN`. Для `plannerCaCertificate` нужен PEM корневого сертификата для цепочки, которую отдаёт сайт. Для цепочки Let's Encrypt, доверенной через ISRG Root X1, используется [PEM ISRG Root X1](https://letsencrypt.org/certs/isrgrootx1.pem). [Проверка цепочек Let's Encrypt](https://letsencrypt.org/certificates/).

После прошивки проверь с телефона через мобильный интернет, что сайт открывается, новое дело появляется на ESP32 и голосовая запись добавляет дело в календарь. Бесплатный тариф относится к хостингу. Использование SpeechKit и YandexGPT зависит от тарифов Yandex Cloud.
