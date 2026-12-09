#include <Arduino.h>
#include <WiFi.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include "audio_format.h"
#include "board_pins.h"
#include "status_display.h"
#include "offline_store.h"
#include "planner_client.h"
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif


constexpr bool MIC_RIGHT_CHANNEL = false;  // false: L/R -> GND; true: L/R -> 3.3 V.
constexpr uint32_t SAMPLE_RATE = 16000;
constexpr uint32_t MAX_SECONDS = 30;  // При наличии включённой PSRAM.
constexpr int MIC_GAIN = 4;           // Усиление PCM перед ограничением амплитуды.
constexpr uint32_t DEBOUNCE_MS = 30;
constexpr uint32_t HOLD_MS = 450;
constexpr uint32_t ERROR_SCREEN_MS = 2000;
constexpr size_t FRAMES_PER_READ = 128;

struct Button {
  bool raw = false;
  bool pressed = false;
  uint32_t changedAt = 0;

  void begin(int pin) {
    pinMode(pin, INPUT_PULLUP);
    raw = pressed = digitalRead(pin) == LOW;
    changedAt = millis();
  }

  bool poll(int pin, uint32_t now) {      // проверяем изменение
    const bool down = digitalRead(pin) == LOW;
    if (down != raw) {
      raw = down;
      changedAt = now;
    }
    if (pressed == raw || now - changedAt < DEBOUNCE_MS) return false;   // Ждём 30 мс стабильного изменения
    pressed = raw;
    return true;
  }
};

i2s_chan_handle_t microphone = nullptr;
uint8_t* wavBuffer = nullptr;
size_t pcmCapacity = 0, pcmBytes = 0;
int32_t inputFrames[FRAMES_PER_READ * 2];
bool ready = false, recording = false, bufferFull = false;
bool storageReady = false, unsavedAudio = false;
bool waitForRelease = true;  // После включения сначала отпусти кнопку.
Button mainButton, previousButton, nextButton;
bool mainPressHandled = true;
uint32_t mainPressedAt = 0, tableAtPress = 0, lastAudioAt = 0, lastWifiRetry = 0;
int previousWifiStatus = -1, peak = 0;
size_t clippedSamples = 0;

PlannerView plannerView;
uint8_t plannerPixels[PLANNER_FRAME_BYTES];
uint32_t tableVersion = 0, drawnStoreRevision = 0;
bool drawnWifi = false, drawnServer = false;
ScreenState screenState = ScreenState::Tasks;
uint32_t errorRequestedAt = 0;

void updateScreen(ScreenState state, const char* detail) {
  if (state == ScreenState::Error) {
    if (screenState == ScreenState::Error) return;
    errorRequestedAt = millis();
  }
  screenState = state;
  showStatus(state, detail, wavBuffer ? pcmCapacity / (SAMPLE_RATE * 2) : 0);
}

void showOfflinePlanner(bool keepSelection) {
  drawnStoreRevision = offlineStoreRevision();
  const bool hasTable = renderOfflineTable(plannerView, plannerPixels, keepSelection);
  drawnWifi = previousWifiStatus == WL_CONNECTED;
  drawnServer = drawnWifi && plannerServerOnline();
  const PlannerIndicators indicators{
    static_cast<uint8_t>(plannerView.page + 1), static_cast<uint8_t>(plannerView.pages),
    static_cast<uint8_t>(plannerView.pending), drawnWifi, drawnServer, plannerView.needsClarification
  };
  tableVersion = showTaskTable(hasTable ? plannerPixels : nullptr, indicators);
  screenState = ScreenState::Tasks;
}

void restorePlannerAfterError() {
  if (screenState != ScreenState::Error || !errorScreenElapsed(errorRequestedAt, ERROR_SCREEN_MS)) return;
  showOfflinePlanner(true);
}

void setLed(bool on) {
  if (LED_PIN >= 0) digitalWrite(LED_PIN, on ? HIGH : LOW);
}

bool setupMicrophone() {
  i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
  channel.dma_desc_num = 8;
  channel.dma_frame_num = FRAMES_PER_READ;
  esp_err_t error = i2s_new_channel(&channel, nullptr, &microphone);
  if (error != ESP_OK) {
    Serial.printf("Ошибка создания I2S: %s\n", esp_err_to_name(error));
    return false;
  }
  i2s_std_config_t config = {};
  config.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
  // INMP441: 64 такта SCK на кадр, два слота по 32 бита.
  // Читаем оба слота, в WAV оставляем только канал микрофона.
  config.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
  config.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  config.gpio_cfg.bclk = static_cast<gpio_num_t>(MIC_SCK);
  config.gpio_cfg.ws = static_cast<gpio_num_t>(MIC_WS);
  config.gpio_cfg.dout = I2S_GPIO_UNUSED;
  config.gpio_cfg.din = static_cast<gpio_num_t>(MIC_SD);
  error = i2s_channel_init_std_mode(microphone, &config);
  if (error == ESP_OK) error = i2s_channel_enable(microphone);
  if (error != ESP_OK) {
    Serial.printf("Ошибка настройки I2S: %s\n", esp_err_to_name(error));
    i2s_del_channel(microphone);
    microphone = nullptr;
    return false;
  }
  return true;
}     

bool allocateAudio() {
  pcmCapacity = SAMPLE_RATE * 2 * MAX_SECONDS;
  if (psramFound()) {
    wavBuffer = static_cast<uint8_t*>(heap_caps_malloc(
        WAV_HEADER_BYTES + pcmCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (wavBuffer == nullptr) {
    // Без PSRAM пробуем 4, 3, 2 секунды, оставляя RAM для Wi-Fi/HTTP.
    for (int seconds = 4; seconds >= 2; --seconds) {
      const size_t bytes = WAV_HEADER_BYTES + SAMPLE_RATE * 2 * seconds;
      const size_t freeInternal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      if (freeInternal < bytes + 80 * 1024) continue;
      wavBuffer = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
      if (wavBuffer != nullptr) {
        pcmCapacity = bytes - WAV_HEADER_BYTES;
        break;
      }
    }
  }
  if (wavBuffer == nullptr) {
    Serial.println("Не хватает памяти для записи. Проверь наличие и настройку PSRAM.");
    return false;
  }
  Serial.printf("Лимит записи: %.1f с; PSRAM: %s\n",
                pcmCapacity / (SAMPLE_RATE * 2.0), psramFound() ? "включена" : "нет/выключена");
  return true;
}

void beginRecording() {
  if (!storageReady || unsavedAudio || !canSaveRecording(WAV_HEADER_BYTES + pcmCapacity)) {  // доступность хранилища и место
    updateScreen(ScreenState::Error, !storageReady ? "STORAGE FAILED" :
                 unsavedAudio ? "RECORDING NOT SAVED" : "STORAGE FULL");
    return;
  }
  // Убираем кадры до нажатия
  for (int i = 0; i < 16; ++i) {
    size_t discarded = 0;
    i2s_channel_read(microphone, inputFrames, sizeof(inputFrames), &discarded, 0);
    if (discarded == 0) break;
  }
  pcmBytes = 0;
  peak = 0;
  clippedSamples = 0;
  bufferFull = false;
  recording = true;     // статус записи
  lastAudioAt = millis();
  setLed(true);
  updateScreen(ScreenState::Recording, "SPEAK NOW");
  Serial.println("Запись. Говори и удерживай кнопку; отпусти для отправки.");
}

bool saveAudioToQueue() {
  makeWavHeader(wavBuffer, static_cast<uint32_t>(pcmBytes), SAMPLE_RATE);  // дописывает заголовок
  unsavedAudio = !saveRecording(wavBuffer, WAV_HEADER_BYTES + pcmBytes);   // передаёт всё в хранилище
  if (unsavedAudio) {                  // Если файл не сохранён, оставляет звук в RAM
    Serial.println("Запись осталась в RAM. Команда r повторяет сохранение.");
    updateScreen(ScreenState::Error, "RECORDING NOT SAVED");
    return false;
  }
  Serial.println("Запись сохранена во флеш-памяти и ждёт отправки.");
  wakePlannerClient();   // будим сетевую задачу
  return true;
}

void finishRecording(bool sendAudio) {
  recording = false;              // выкл запись
  notifyRecordingFinished();
  waitForRelease = true;
  setLed(false);
  Serial.printf("Записано %.2f с, пик: %d/32768, отсчётов с клиппингом: %u\n",
                pcmBytes / (SAMPLE_RATE * 2.0), peak, static_cast<unsigned>(clippedSamples));
  if (!sendAudio) {  // выйти если ошибка
    updateScreen(ScreenState::Error, "I2S READ");
    return;
  }
  if (pcmBytes < SAMPLE_RATE * 2 / 5) {   // выйти если меньше 0,2 с (6400 байт)
    updateScreen(ScreenState::Error, "TOO SHORT");
    return;
  }
  if (peak == 0) Serial.println("В записи нули: проверь питание, SD и L/R микрофона.");
  if (saveAudioToQueue()) showOfflinePlanner(true); // сохраняем
}

bool canBrowseTasks() {
  return !recording && screenState != ScreenState::Error && screenState != ScreenState::Answer;
}

bool tableIsVisible() {
  return screenState == ScreenState::Tasks && tableVersion && displayedTaskTable() == tableVersion;
}

void movePlanner(int direction) {
  if (plannerView.selection < 0) {
    plannerView.page = (plannerView.page + plannerView.pages + direction) % plannerView.pages;
  } else if (plannerView.count) {
    plannerView.selection = (plannerView.selection + plannerView.count + direction) % plannerView.count;
  }
  showOfflinePlanner(false);
}

void handleShortPress() {
  if (!canBrowseTasks() || !tableIsVisible() || tableAtPress != tableVersion) return; // Нажатие должно относиться к видимому кадру
  if (plannerView.selection < 0) {
    if (plannerView.count == 0) return;          // первое короткое нажатие выделяет дело
    plannerView.selection = plannerView.page * TASKS_PER_PAGE;
  } else if (plannerView.selectedTask.id[0]) {   // второе удаляет его
    if (!saveDeletion(plannerView.selectedTask)) {
      updateScreen(ScreenState::Error, "DELETE NOT SAVED");
      return;
    }
    wakePlannerClient();
  }
  showOfflinePlanner(false);
}

void pollButtons() {
  const uint32_t now = millis();
  const bool mainChanged = mainButton.poll(BUTTON_PIN, now);
  const bool previousPressed = previousButton.poll(PREVIOUS_BUTTON_PIN, now) && previousButton.pressed;
  const bool nextPressed = nextButton.poll(NEXT_BUTTON_PIN, now) && nextButton.pressed;

  if (screenState == ScreenState::Answer) {       // закрыть ответ Алисы
    if ((mainChanged && mainButton.pressed) || previousPressed || nextPressed) {
      mainPressHandled = true;
      showOfflinePlanner(true);
    }
    return;
  }
  if (mainChanged && mainButton.pressed) {    // запоминаем время и номер видимого кадра
    mainPressedAt = now;
    mainPressHandled = waitForRelease;   // флаг для выполнения только 1 раз
    tableAtPress = tableIsVisible() ? tableVersion : 0;
  }
  if (screenState == ScreenState::Error) mainPressHandled = true;
  if (mainButton.pressed && mainButton.raw && !mainPressHandled && now - mainPressedAt >= HOLD_MS) {    // Проверка удержания
    if (plannerView.selection >= 0) {   // если выделение, то выход удержанием
      plannerView.selection = -1;
      mainPressHandled = true;
      showOfflinePlanner(false);
    } else {                           // если нет, то запись
      mainPressHandled = true;
      if (ready) beginRecording();
    }
  }
  if (mainChanged && !mainButton.pressed) {   // при подтвержд. отпускании заканчивает запись или переходит в выделение
    if (recording) finishRecording(true);
    else if (!mainPressHandled && !waitForRelease && now - mainPressedAt < HOLD_MS) handleShortPress();
    return;
  }
  if (!mainButton.raw && !mainButton.pressed && now - mainButton.changedAt >= DEBOUNCE_MS)
    waitForRelease = false;
  if (!mainButton.raw && !mainButton.pressed && canBrowseTasks()) {  //  боковые кнопки двигают страницу или выделение
    if (previousPressed) movePlanner(-1);
    else if (nextPressed) movePlanner(1);
  }
}

void readMicrophone() {
  size_t received = 0;
  const esp_err_t error = i2s_channel_read(microphone, inputFrames, sizeof(inputFrames),
                                         &received, recording ? 20 : 0);  // получение очередной порции данных
  if (error != ESP_OK && error != ESP_ERR_TIMEOUT) {
    Serial.printf("Ошибка чтения I2S: %s\n", esp_err_to_name(error));
    if (recording) finishRecording(false);
    ready = false;
    updateScreen(ScreenState::Error, "I2S READ");
    return;
  }
  if (!recording) return;  // Вне записи кадры только выбрасываем
  if (received > 0) lastAudioAt = millis();
  if (millis() - lastAudioAt > 1000) {
    Serial.println("I2S не выдаёт данные. Запись остановлена; проверь микрофон.");
    finishRecording(false);
    return;
  }
  if (bufferFull) return;
  const size_t frames = received / (sizeof(int32_t) * 2);
  for (size_t i = 0; i < frames; ++i) {
    if (pcmBytes + 2 > pcmCapacity) {
      bufferFull = true;
      updateScreen(ScreenState::BufferFull, "RELEASE BUTTON");
      setLed(false);
      Serial.println("Достигнут лимит памяти. Запись остановлена; отпусти кнопку для отправки.");
      break;
    }
    bool clipped = false;
    const int16_t sample = microphoneToPcm16(inputFrames[i * 2 + (MIC_RIGHT_CHANNEL ? 1 : 0)], MIC_GAIN, clipped);
    if (clipped) ++clippedSamples;
    const int level = sample < 0 ? -static_cast<int>(sample) : static_cast<int>(sample);
    if (level > peak) peak = level;
    putLe16(wavBuffer + WAV_HEADER_BYTES + pcmBytes, static_cast<uint16_t>(sample));  // Дописываем отсчёт после заголовка.
    pcmBytes += 2;
  }
}

void pollWifi() {
  const int status = WiFi.status();
  digitalWrite(WIFI_LED_PIN, status == WL_CONNECTED ? HIGH : LOW);
  if (status != previousWifiStatus) {
    previousWifiStatus = status;
    if (status == WL_CONNECTED) {
      Serial.print("Wi-Fi подключён. IP ESP32: ");
      Serial.println(WiFi.localIP());
      wakePlannerClient();
    } else {
      Serial.println("Wi-Fi не подключён. Планировщик работает с локальной памятью.");
    }
  }
  if (!recording && status != WL_CONNECTED && millis() - lastWifiRetry >= 10000) {
    lastWifiRetry = millis();
    WiFi.reconnect();
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  digitalWrite(EPD_CS, HIGH);
  pinMode(EPD_CS, OUTPUT);
  digitalWrite(EPD_RST, LOW);
  pinMode(EPD_RST, OUTPUT);
  digitalWrite(EPD_DC, LOW);
  pinMode(EPD_DC, OUTPUT);
  digitalWrite(EPD_SCK, LOW);
  pinMode(EPD_SCK, OUTPUT);
  digitalWrite(EPD_MOSI, LOW);
  pinMode(EPD_MOSI, OUTPUT);
  pinMode(EPD_BUSY, INPUT);
  pinMode(BATTERY_ADC, INPUT);
  digitalWrite(WIFI_LED_PIN, LOW);
  pinMode(WIFI_LED_PIN, OUTPUT);
  mainButton.begin(BUTTON_PIN);
  previousButton.begin(PREVIOUS_BUTTON_PIN);
  nextButton.begin(NEXT_BUTTON_PIN);
  if (LED_PIN >= 0) pinMode(LED_PIN, OUTPUT);
  setLed(false);
  Serial.println("Voice-planner: INMP441 -> WAV -> HTTP");
  if (!beginStatusDisplay()) Serial.println("DISPLAY ERROR: task allocation failed.");
  storageReady = beginOfflineStore();  //  хранилище
  ready = setupMicrophone() && allocateAudio();   // готовы ли микрофон и аудиобуфер
  if (!storageReady) updateScreen(ScreenState::Error, "STORAGE FAILED");
  else if (!ready) updateScreen(ScreenState::Error, "MIC OR MEMORY");
  else showOfflinePlanner(false);  // показываем сохранённый список
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
#ifdef PLANNER_HTTPS_ENABLED
  if (storageReady && !beginPlannerClient(serverUrl, plannerCaCertificate, plannerDeviceToken))
#else
  if (storageReady && !beginPlannerClient(serverUrl))
#endif
    Serial.println("Синхронизация недоступна. Проверь URL и память ESP32.");
}

void handleOfflineEvents() {
  if (recording || mainButton.pressed || screenState == ScreenState::Error ||
      screenState == ScreenState::Answer) return;
  if (takePlannerAnswer(plannerPixels)) {  // Забираем готовое изображение ответа Алисы
    screenState = ScreenState::Answer;
    showAnswer(plannerPixels);
    return;
  }
  if (const char* failure = takePlannerError()) {  // Сообщение об ошибке
    updateScreen(ScreenState::Error, failure);
    return;
  }
  const bool wifi = previousWifiStatus == WL_CONNECTED;
  if (drawnStoreRevision != offlineStoreRevision() || wifi != drawnWifi ||
      (wifi && plannerServerOnline()) != drawnServer) showOfflinePlanner(true);
}

void loop() {
  advancePlannerDay();
  pollButtons();
  if (ready) readMicrophone();
  pollWifi();
  setLed(recording ? !bufferFull : plannerUploading());
  handleOfflineEvents();        // проверка ответа от сервера
  restorePlannerAfterError();
  while (Serial.available()) {
    const char command = Serial.read();
    if ((command == 'n' || command == 'N') && canBrowseTasks()) movePlanner(1);
    if ((command == 'r' || command == 'R') && canBrowseTasks()) {
      if (unsavedAudio && saveAudioToQueue()) showOfflinePlanner(true);
      wakePlannerClient();
    }
  }
  delay(1);
}
