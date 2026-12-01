#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <atomic>
#include "offline_store.h"
#include "planner_client.h"
#include "planner_protocol.h"

namespace {
String baseUrl, uploadUrl, catalogRevision;
TaskHandle_t worker = nullptr;
std::atomic<bool> uploading{false};
std::atomic<bool> serverOnline{false};
std::atomic<const char*> errorMessage{nullptr};

constexpr uint32_t IDLE_SYNC_MS = 30000;
constexpr uint32_t OUTBOX_SYNC_MS = 2000;

const char* field(cJSON* root, const char* name) {
  cJSON* value = cJSON_GetObjectItemCaseSensitive(root, name);
  return cJSON_IsString(value) ? value->valuestring : "";
}

bool syncCatalog(const PendingOperation* completed = nullptr) {
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(2500);
  http.setTimeout(5000);
  const char* headers[] = {"ETag", "X-Planner-Time"};
  http.collectHeaders(headers, 2);
  if (!http.begin(client, baseUrl + "/display/tasks.bin")) return false;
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
  const bool downloaded = http.writeToStream(&file) == size;
  file.flush();
  file.close();
  if (!downloaded || !installStagedCatalog(completed)) {
    discardStagedCatalog();
    return false;
  }
  catalogRevision = http.header("ETag");
  return true;
}

PlannerJobState uploadRecording(const PendingOperation& operation, String& jobId) {
  File file = openPendingRecording(operation);
  if (!file) return PlannerJobState::Invalid;
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(3500);
  http.setTimeout(15000);
  if (!http.begin(client, uploadUrl)) return PlannerJobState::Invalid;
  http.addHeader("Content-Type", "audio/wav");
  http.addHeader("X-Recording-Id", operation.task.id);
  uploading.store(true);
  const int code = http.sendRequest("POST", &file, file.size());
  uploading.store(false);
  serverOnline.store(code == 200);
  Serial.printf("Отправка WAV из очереди: HTTP %d\n", code);
  if (code != 200) return PlannerJobState::Invalid;
  cJSON* json = cJSON_Parse(http.getString().c_str());
  const char* id = field(json, "job_id");
  const char* state = field(json, "processing");
  PlannerJobState result = PlannerJobState::Invalid;
  if (validPlannerAck(field(json, "status"), id, state)) {
    jobId = id;
    result = plannerJobState(state);
  }
  cJSON_Delete(json);
  return result;
}

PlannerJobState pollRecording(String& jobId) {
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(2500);
  http.setTimeout(5000);
  if (!http.begin(client, baseUrl + "/jobs/" + jobId + "?compact=true")) return PlannerJobState::Invalid;
  const int code = http.GET();
  serverOnline.store(code == 200 || code == 404);
  if (code == 404) jobId = "";
  if (code != 200) return PlannerJobState::Invalid;
  cJSON* json = cJSON_Parse(http.getString().c_str());
  const auto state = jobId == field(json, "id") ? plannerJobState(field(json, "state"))
                                               : PlannerJobState::Invalid;
  if (state == PlannerJobState::Failed) Serial.println("Planner: " + String(field(json, "error")));
  cJSON_Delete(json);
  return state;
}

int deleteTask(const CachedTask& task) {
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(2500);
  http.setTimeout(5000);
  char version[24];
  snprintf(version, sizeof(version), "%llu", static_cast<unsigned long long>(task.version));
  if (!http.begin(client, baseUrl + "/planner/tasks/" + task.id + "?version=" + version +
                           "&accept_deleted=true")) return 0;
  const int code = http.sendRequest("DELETE");
  serverOnline.store(code == 204 || code == 409);
  return code;
}

void clientTask(void*) {
  bool connected = false;
  uint32_t lastRequest = 0, interval = IDLE_SYNC_MS;
  String jobId;
  bool operationDone = false;
  const char* operationError = nullptr;
  while (true) {
    const bool notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200)) > 0;
    if (WiFi.status() != WL_CONNECTED) {
      connected = false;
      serverOnline.store(false);
      continue;
    }
    if (connected && !notified && millis() - lastRequest < interval) continue;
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
        const auto state = jobId.isEmpty() ? uploadRecording(operation, jobId) : pollRecording(jobId);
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
    if (!operationDone) continue;
    // Новый список и число ожидающих действий публикуются одним обновлением.
    const bool synced = syncCatalog(&operation);
    if (synced) {
      if (operationError) errorMessage.store(operationError);
      operationDone = false;
      operationError = nullptr;
      jobId = "";
    }
  }
}
}

bool beginPlannerClient(const char* voiceUrl) {
  uploadUrl = voiceUrl;
  baseUrl = uploadUrl;
  if (!baseUrl.endsWith("/voice")) return false;
  baseUrl.remove(baseUrl.length() - 6);
  return xTaskCreatePinnedToCore(clientTask, "planner-http", 6144, nullptr, 1, &worker, 0) == pdPASS;
}

void wakePlannerClient() {
  if (worker) xTaskNotifyGive(worker);
}

bool plannerUploading() { return uploading.load(); }
bool plannerServerOnline() { return serverOnline.load(); }

const char* takePlannerError() { return errorMessage.exchange(nullptr); }
