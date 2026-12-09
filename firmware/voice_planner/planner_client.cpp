#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <string.h>
#include <time.h>
#include "offline_store.h"
#include "planner_client.h"
#include "planner_protocol.h"

namespace {
String baseUrl, uploadUrl, catalogRevision;
const char* trustedCa = nullptr;
String deviceAuthorization;
TaskHandle_t worker = nullptr;
std::atomic<bool> uploading{false};
std::atomic<bool> serverOnline{false};
std::atomic<const char*> errorMessage{nullptr};
uint8_t answerPixels[PLANNER_FRAME_BYTES];
std::atomic<bool> answerReady{false};

constexpr uint32_t IDLE_SYNC_MS = 30000;
constexpr uint32_t OUTBOX_SYNC_MS = 2000;
constexpr uint8_t MAX_ANSWER_ATTEMPTS = 3;
constexpr time_t MIN_TLS_TIME = 1704067200;  // 01.01.2024 UTC.

class PlannerSecureClient final : public WiFiClientSecure {
  const bool paceUpload;

public:
  explicit PlannerSecureClient(bool paceUpload) : paceUpload(paceUpload) {}

  size_t write(const uint8_t* bytes, size_t size) override {
    if (!paceUpload || size <= 512) return WiFiClientSecure::write(bytes, size);

    size_t sent = 0;
    while (sent < size) {
      const size_t count = std::min<size_t>(1024, size - sent);
      const size_t written = WiFiClientSecure::write(bytes + sent, count);
      sent += written;
      if (written != count) break;
      // Даём TCP освободить буфер между порциями записи.
      delay(12);
    }
    return sent;
  }
};

class PlannerRequest {
  std::unique_ptr<WiFiClient> client;

public:
  HTTPClient http;

  bool begin(const String& url, int32_t connectTimeout, uint16_t readTimeout,
             bool paceUpload = false) {
    if (trustedCa) {
      auto secure = std::make_unique<PlannerSecureClient>(paceUpload);
      secure->setCACert(trustedCa);
      secure->setHandshakeTimeout(12);
      client = std::move(secure);
    } else {
      client = std::make_unique<WiFiClient>();
    }
    http.setConnectTimeout(connectTimeout);
    http.setTimeout(readTimeout);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (!http.begin(*client, url)) return false;
    if (trustedCa) http.addHeader("Authorization", deviceAuthorization);
    return true;
  }
};

class AnswerStream : public Stream {
  size_t written = 0;

public:
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  size_t write(uint8_t byte) override { return write(&byte, 1); }
  size_t write(const uint8_t* bytes, size_t count) override {
    if (count > sizeof(answerPixels) - written) return 0;
    memcpy(answerPixels + written, bytes, count);
    written += count;
    return count;
  }
};

const char* field(cJSON* root, const char* name) {
  cJSON* value = cJSON_GetObjectItemCaseSensitive(root, name);
  return cJSON_IsString(value) ? value->valuestring : "";
}

bool syncCatalog(const PendingOperation* completed = nullptr) {
  PlannerRequest request;
  if (!request.begin(baseUrl + "/display/tasks.bin", 2500, 5000)) return false;
  HTTPClient& http = request.http;
  const char* headers[] = {"ETag", "X-Planner-Time"};
  http.collectHeaders(headers, 2);
  if (!catalogRevision.isEmpty()) http.addHeader("If-None-Match", catalogRevision);
  const int code = http.GET();
  serverOnline.store(code == 200 || code == 304);
  if (code == 200 || code == 304) {
    const String timestamp = http.header("X-Planner-Time");
    if (!timestamp.isEmpty()) syncPlannerClock(strtoul(timestamp.c_str(), nullptr, 10));
  }
  if (code == 304)
    return !catalogRevision.isEmpty() && (!completed || finishPendingOperation(*completed));
  const int size = http.getSize();
  if (code != 200 || size <= 0 || size > maxCatalogBytes()) {
    Serial.printf("Список дел: HTTP %d, размер %d. Использую сохранённый список.\n", code, size);
    return false;
  }
  File file = stageCatalog();
  if (!file) return false;
  const int received = http.writeToStream(&file);
  file.flush();
  file.close();
  if (received != size || !installStagedCatalog(completed)) {
    Serial.printf("Список дел не сохранён: получено %d из %d байт.\n", received, size);
    discardStagedCatalog();
    return false;
  }
  catalogRevision = http.header("ETag");
  return true;
}

PlannerJobState uploadRecording(const PendingOperation& operation, String& jobId) {
  File file = openPendingRecording(operation);
  if (!file) return PlannerJobState::Invalid;
  PlannerRequest request;
  if (!request.begin(uploadUrl, 5000, 18000, true)) return PlannerJobState::Invalid;
  HTTPClient& http = request.http;
  http.addHeader("Content-Type", "audio/wav");
  http.addHeader("X-Recording-Id", operation.task.id);
  const size_t size = file.size();
  std::unique_ptr<uint8_t, decltype(&free)> payload(
      trustedCa && size ? static_cast<uint8_t*>(ps_malloc(size)) : nullptr, free);
  if (payload && file.read(payload.get(), size) != size) {
    Serial.println("Не удалось прочитать WAV из очереди.");
    return PlannerJobState::Invalid;
  }
  uploading.store(true);
  const int code = payload ? http.POST(payload.get(), size) : http.sendRequest("POST", &file, size);
  uploading.store(false);
  serverOnline.store(code == 200);
  Serial.printf("Отправка WAV из очереди: HTTP %d, %u байт\n", code, static_cast<unsigned>(size));
  if (code != 200) return PlannerJobState::Invalid;
  cJSON* json = cJSON_Parse(http.getString().c_str());
  const char* id = field(json, "job_id");
  const char* state = field(json, "processing");
  PlannerJobState result = PlannerJobState::Invalid;
  if (validPlannerAck(field(json, "status"), id, state)) {
    jobId = id;
    result = plannerJobState(state);
  } else {
    Serial.println("Сервер не подтвердил приём записи: неожиданный ответ /voice.");
  }
  cJSON_Delete(json);
  return result;
}

PlannerJobState pollRecording(String& jobId, bool& hasAnswer) {
  PlannerRequest request;
  if (!request.begin(baseUrl + "/jobs/" + jobId + "?compact=true", 2500, 5000))
    return PlannerJobState::Invalid;
  HTTPClient& http = request.http;
  const int code = http.GET();
  serverOnline.store(code == 200 || code == 404);
  if (code == 404) jobId = "";
  if (code != 200) {
    Serial.printf("Статус записи: HTTP %d\n", code);
    return PlannerJobState::Invalid;
  }
  cJSON* json = cJSON_Parse(http.getString().c_str());
  const auto state = jobId == field(json, "id") ? plannerJobState(field(json, "state"))
                                               : PlannerJobState::Invalid;
  hasAnswer = state == PlannerJobState::Done && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "has_answer"));
  if (state == PlannerJobState::Invalid) Serial.println("Неожиданный ответ /jobs.");
  if (state == PlannerJobState::Failed) Serial.println("Planner: " + String(field(json, "error")));
  cJSON_Delete(json);
  return state;
}

bool downloadAnswer(const String& jobId) {
  PlannerRequest request;
  if (!request.begin(baseUrl + "/jobs/" + jobId + "/answer.bin", 2500, 10000)) return false;
  HTTPClient& http = request.http;
  const int code = http.GET();
  const int expected = sizeof(answerPixels);
  const int size = http.getSize();
  if (code != 200 || (size != -1 && size != expected)) {
    Serial.printf("Ответ Алисы: HTTP %d, заявлено %d байт.\n", code, size);
    return false;
  }
  AnswerStream stream;
  const int received = http.writeToStream(&stream);
  if (received != expected) Serial.printf("Ответ Алисы: получено %d из %d байт.\n", received, expected);
  return received == expected;
}

int deleteTask(const CachedTask& task) {
  char version[24];
  snprintf(version, sizeof(version), "%llu", static_cast<unsigned long long>(task.version));
  PlannerRequest request;
  if (!request.begin(baseUrl + "/planner/tasks/" + task.id + "?version=" + version +
                     "&accept_deleted=true", 2500, 5000)) return 0;
  HTTPClient& http = request.http;
  const int code = http.sendRequest("DELETE");
  serverOnline.store(code == 204 || code == 409);
  return code;
}

void clientTask(void*) {
  bool connected = false;
  bool clockRequested = false;
  uint32_t lastRequest = 0, interval = IDLE_SYNC_MS;
  String jobId;
  bool operationDone = false;
  bool questionAnswered = false;
  bool downloadedAnswer = false;
  uint8_t answerAttempts = 0;
  const char* operationError = nullptr;
  while (true) {
    const bool notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200)) > 0;
    if (WiFi.status() != WL_CONNECTED) {
      connected = false;
      clockRequested = false;
      serverOnline.store(false);
      continue;
    }
    if (trustedCa && time(nullptr) < MIN_TLS_TIME) {
      if (!clockRequested) {
        configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
        clockRequested = true;
      }
      continue;
    }
    if (connected && !notified && millis() - lastRequest < interval) continue;  // Уведомление позволяет опросить раньше
    connected = true;
    lastRequest = millis();

    PendingOperation operation;
    if (!firstPendingOperation(operation)) {
      const bool synced = syncCatalog();
      interval = synced ? IDLE_SYNC_MS : OUTBOX_SYNC_MS * 3;
      continue;
    }
    interval = OUTBOX_SYNC_MS;
    if (!operationDone) {
      if (operation.kind == OperationKind::Recording) {
        bool hasAnswer = false;
        const bool sentNow = jobId.isEmpty();  // Без ID отправляем WAV, с ID опрашиваем задание.
        const auto state = sentNow ? uploadRecording(operation, jobId) : pollRecording(jobId, hasAnswer);
        // Повторная отправка может сразу вернуть done. Результат всё равно нужен из /jobs.
        if (sentNow && state == PlannerJobState::Done) continue;
        questionAnswered = hasAnswer;
        operationDone = state == PlannerJobState::Done || state == PlannerJobState::Failed ||
                        state == PlannerJobState::NeedsConfiguration;
        if (state == PlannerJobState::Failed) operationError = "CLOUD FAILED";
        else if (state == PlannerJobState::NeedsConfiguration) operationError = "CLOUD NOT SET";
      } else {
        const int code = deleteTask(operation.task);
        operationDone = code == 204 || code == 409;
        if (code == 409) operationError = "LIST CHANGED";
      }
    }
    if (questionAnswered && !downloadedAnswer && !operationError) {
      if (answerReady.load()) continue;  // Ждём, пока скетч заберёт предыдущий ответ.
      downloadedAnswer = downloadAnswer(jobId);
      if (!downloadedAnswer) {
        if (++answerAttempts < MAX_ANSWER_ATTEMPTS) continue;
        operationError = "ANSWER FAILED";
      }
    }
    if (!operationDone) continue;
    // У вопроса уже есть результат на сервере, поэтому обновление списка не требуется
    const bool finished = questionAnswered ? finishPendingOperation(operation) : syncCatalog(&operation);
    if (finished) {
      if (downloadedAnswer) answerReady.store(true);
      if (operationError) errorMessage.store(operationError);
      operationDone = false;
      questionAnswered = false;
      downloadedAnswer = false;
      answerAttempts = 0;
      operationError = nullptr;
      jobId = "";
    }
  }
}
}

bool beginPlannerClient(const char* voiceUrl, const char* caCertificate, const char* accessToken) {
  uploadUrl = voiceUrl;
  const bool https = uploadUrl.startsWith("https://");
  if (!uploadUrl.endsWith("/voice") || uploadUrl.indexOf('?') >= 0 || uploadUrl.indexOf('#') >= 0) return false;
  if (https) {
    if (!caCertificate || !*caCertificate || !accessToken || !*accessToken) return false;
    trustedCa = caCertificate;
    deviceAuthorization = String("Bearer ") + accessToken;
  } else if (!uploadUrl.startsWith("http://") || caCertificate || accessToken) {
    return false;
  }
  baseUrl = uploadUrl;
  baseUrl.remove(baseUrl.length() - 6);
  return xTaskCreatePinnedToCore(clientTask, "planner-http", https ? 10240 : 6144,
                                 nullptr, 1, &worker, 0) == pdPASS;
}

void wakePlannerClient() {
  if (worker) xTaskNotifyGive(worker);
}

bool plannerUploading() { return uploading.load(); }
bool plannerServerOnline() { return serverOnline.load(); }

const char* takePlannerError() { return errorMessage.exchange(nullptr); }

bool takePlannerAnswer(uint8_t* pixels) {
  if (!answerReady.load()) return false;
  memcpy(pixels, answerPixels, sizeof(answerPixels));
  answerReady.store(false);
  return true;
}
