#include <Arduino.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <algorithm>
#include <atomic>
#include <vector>
#include "offline_store.h"
#include "planner_protocol.h"

namespace {
constexpr char CATALOG_PATH[] = "/tasks.bin";
constexpr char STAGED_CATALOG[] = "/tasks.tmp";
constexpr char OUTBOX_PATH[] = "/outbox";
constexpr char STAGED_OPERATION[] = "/operation.tmp";
constexpr size_t LINE_BYTES = 184 / 8;
constexpr size_t HEADER_BYTES = 41 * LINE_BYTES;
constexpr size_t VPL1_ROW_BYTES = 50 * LINE_BYTES;
constexpr size_t VPL2_ROW_BYTES = 55 * LINE_BYTES;
constexpr size_t ROW_HEIGHT = 47;
constexpr size_t ROW_BYTES = ROW_HEIGHT * LINE_BYTES;
constexpr size_t CATALOG_PREFIX_BYTES = 12;
constexpr size_t CATALOG_HEADER_BYTES = CATALOG_PREFIX_BYTES + 2 * HEADER_BYTES;
constexpr size_t TASK_METADATA_BYTES = 32 + 8;
constexpr size_t DATED_METADATA_BYTES = TASK_METADATA_BYTES + 4;
constexpr size_t MAX_RECORD_BYTES = TASK_METADATA_BYTES + VPL2_ROW_BYTES;
constexpr size_t STORAGE_RESERVE =
    CATALOG_HEADER_BYTES + MAX_OFFLINE_TASKS * MAX_RECORD_BYTES + 128 * 1024;
constexpr size_t MIN_FREE_FOR_DELETE = 16 * 1024;
constexpr uint32_t SECONDS_PER_DAY = 86400;
constexpr uint32_t MOSCOW_OFFSET_SECONDS = 3 * 3600;

SemaphoreHandle_t storeMutex = nullptr;
std::vector<CachedTask> catalog;
std::vector<PendingOperation> outbox;
std::atomic<uint32_t> storeRevision{0};
uint32_t lastSequence = 0;
bool hasCatalog = false;
bool needsClarification = false;
size_t storedRowBytes = ROW_BYTES;
size_t storedMetadataBytes = DATED_METADATA_BYTES;
Preferences datePreferences;
bool dateStorageReady = false;
uint32_t knownDay = 0, clockSeconds = 0;
int64_t clockSetAt = 0;

class StoreLock {
public:
  StoreLock() { xSemaphoreTake(storeMutex, portMAX_DELAY); }
  ~StoreLock() { xSemaphoreGive(storeMutex); }
};

uint64_t readLe(const uint8_t* bytes, size_t size) {
  uint64_t value = 0;
  for (size_t i = 0; i < size; ++i) value |= static_cast<uint64_t>(bytes[i]) << (8 * i);
  return value;
}

bool partitionIsBlank() {
  const auto* partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                                                   "spiffs");
  if (!partition) return false;
  uint8_t bytes[128];
  // Проверяем оба блока метаданных LittleFS перед первым форматированием.
  for (size_t offset = 0; offset < 8192; offset += sizeof(bytes)) {
    if (esp_partition_read(partition, offset, bytes, sizeof(bytes)) != ESP_OK ||
        !std::all_of(bytes, bytes + sizeof(bytes), [](uint8_t byte) { return byte == 0xFF; }))
      return false;
  }
  return true;
}

size_t taskRecordOffset(size_t index, size_t rowBytes, size_t metadataBytes) {
  return CATALOG_HEADER_BYTES + index * (metadataBytes + rowBytes);
}

bool readCatalog(const char* path, std::vector<CachedTask>& tasks, bool& clarification,
                 size_t& rowBytes, size_t& metadataBytes) {
  File file = LittleFS.open(path);
  uint8_t header[CATALOG_PREFIX_BYTES];
  if (!file || file.read(header, sizeof(header)) != sizeof(header)) return false;
  metadataBytes = TASK_METADATA_BYTES;
  if (memcmp(header, "VPL3", 4) == 0) {
    rowBytes = ROW_BYTES;
    metadataBytes = DATED_METADATA_BYTES;
  } else if (memcmp(header, "VPL2", 4) == 0) rowBytes = VPL2_ROW_BYTES;
  else if (memcmp(header, "VPL1", 4) == 0) rowBytes = VPL1_ROW_BYTES;
  else return false;
  const size_t count = readLe(header + 4, 4);
  if (count > MAX_OFFLINE_TASKS || file.size() != taskRecordOffset(count, rowBytes, metadataBytes)) return false;
  clarification = (header[8] & 1) != 0;
  tasks.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    CachedTask task;
    uint8_t versionAndDay[12];
    const size_t fieldsBytes = metadataBytes - 32;
    if (!file.seek(taskRecordOffset(i, rowBytes, metadataBytes)) ||
        file.read(reinterpret_cast<uint8_t*>(task.id), 32) != 32 ||
        file.read(versionAndDay, fieldsBytes) != fieldsBytes || !validPlannerJobId(task.id))
      return false;
    task.version = readLe(versionAndDay, 8);
    if (metadataBytes == DATED_METADATA_BYTES) task.dueDay = readLe(versionAndDay + 8, 4);
    if (task.version > INT64_MAX) return false;
    tasks.push_back(task);
  }
  return true;
}

String operationPath(const PendingOperation& operation) {
  char filename[60];
  snprintf(filename, sizeof(filename), "%s/%010lu-%s.%s", OUTBOX_PATH,
           static_cast<unsigned long>(operation.sequence), operation.task.id,
           operation.kind == OperationKind::Delete ? "del" : "wav");
  return String(filename);
}

void loadOutbox() {
  File directory = LittleFS.open(OUTBOX_PATH);
  if (!directory || !directory.isDirectory()) return;
  for (File file = directory.openNextFile(); file; file = directory.openNextFile()) {
    const char* name = file.name();
    if (strlen(name) != 47 || name[10] != '-') continue;
    char* end;
    const unsigned long sequence = strtoul(name, &end, 10);
    if (end != name + 10 || !sequence) continue;
    PendingOperation operation;
    operation.sequence = sequence;
    memcpy(operation.task.id, name + 11, 32);
    if (!validPlannerJobId(operation.task.id)) continue;
    if (!strcmp(name + 43, ".del")) {
      uint8_t version[8];
      if (file.read(version, sizeof(version)) != sizeof(version)) continue;
      operation.kind = OperationKind::Delete;
      operation.task.version = readLe(version, sizeof(version));
    } else if (strcmp(name + 43, ".wav") != 0 || file.size() < 6444 || file.size() > 960044) {
      continue;
    }
    lastSequence = std::max(lastSequence, operation.sequence);
    outbox.push_back(operation);
  }
  std::sort(outbox.begin(), outbox.end(), [](const PendingOperation& a, const PendingOperation& b) {
    return a.sequence < b.sequence;
  });
}

bool deletedLocally(const CachedTask& task) {
  return std::any_of(outbox.begin(), outbox.end(), [&task](const PendingOperation& operation) {
    return operation.kind == OperationKind::Delete && strcmp(task.id, operation.task.id) == 0;
  });
}

bool expiredTask(const CachedTask& task) {
  return task.dueDay && task.dueDay < knownDay;
}

void rememberDay(int64_t uptime) {
  const uint64_t elapsedSeconds = (uptime - clockSetAt) / 1000000;
  const uint32_t day = (clockSeconds + elapsedSeconds + MOSCOW_OFFSET_SECONDS) / SECONDS_PER_DAY;
  if (day <= knownDay) return;
  knownDay = day;
  if (dateStorageReady && datePreferences.putUInt("day", day) == 0)
    Serial.println("Не удалось сохранить текущий день планировщика.");
  ++storeRevision;
}

bool saveOperation(PendingOperation& operation, const uint8_t* bytes, size_t size) {
  operation.sequence = lastSequence + 1;   // следующий порядк. номер
  File file = LittleFS.open(STAGED_OPERATION, FILE_WRITE);   // открывает файл и записывает данные
  if (!file) return false;
  const bool written = file.write(bytes, size) == size;   // проверка записи
  file.flush();
  file.close();
  file = LittleFS.open(STAGED_OPERATION);
  const bool complete = written && file && file.size() == size;
  file.close();
  if (!complete || !LittleFS.rename(STAGED_OPERATION, operationPath(operation).c_str())) {  // Переименовывает
    LittleFS.remove(STAGED_OPERATION);
    return false;
  }
  lastSequence = operation.sequence;
  outbox.push_back(operation);   // добавляет действие в очередь в RAM
  ++storeRevision;  
  return true;
}

bool recordingFits(size_t bytes) {
  const size_t total = LittleFS.totalBytes();
  const size_t used = LittleFS.usedBytes();
  return outbox.size() + 1 < MAX_PENDING_OPERATIONS && total > used && total - used >= bytes + STORAGE_RESERVE;
}

bool removeHeadOperation(const PendingOperation& operation) {
  if (outbox.empty() || outbox.front().sequence != operation.sequence ||
      !LittleFS.remove(operationPath(operation).c_str())) return false;
  outbox.erase(outbox.begin());
  return true;
}

void completeRow(uint8_t* row) {
  for (size_t y = 0; y < ROW_HEIGHT; ++y) {
    for (unsigned x : {0U, 34U, 73U, 183U})
      row[y * LINE_BYTES + x / 8] &= ~(0x80 >> (x % 8));
  }
  memset(row + ROW_BYTES - LINE_BYTES, 0, LINE_BYTES);
}
}

bool beginOfflineStore() {
  if (!LittleFS.begin(false) && (!partitionIsBlank() || !LittleFS.begin(true))) {
    Serial.println("LittleFS: не удалось открыть флеш-память планировщика.");
    return false;
  }
  if (!LittleFS.exists(OUTBOX_PATH) && !LittleFS.mkdir(OUTBOX_PATH)) return false;
  storeMutex = xSemaphoreCreateMutex();
  if (!storeMutex) return false;
  dateStorageReady = datePreferences.begin("planner-date", false);
  if (dateStorageReady) knownDay = datePreferences.getUInt("day", 0);
  if (LittleFS.exists(STAGED_CATALOG)) LittleFS.remove(STAGED_CATALOG);
  if (LittleFS.exists(STAGED_OPERATION)) LittleFS.remove(STAGED_OPERATION);
  hasCatalog = LittleFS.exists(CATALOG_PATH) &&
               readCatalog(CATALOG_PATH, catalog, needsClarification, storedRowBytes, storedMetadataBytes);
  if (!hasCatalog) catalog.clear();
  loadOutbox();
  return true;
}

uint32_t offlineStoreRevision() { return storeRevision.load(); }

void syncPlannerClock(uint32_t unixSeconds) {
  if (unixSeconds < 1577836800) return;
  StoreLock lock;
  clockSeconds = unixSeconds;
  clockSetAt = esp_timer_get_time();
  rememberDay(clockSetAt);
}

void advancePlannerDay() {
  if (!storeMutex) return;
  static int64_t nextCheck = 0;
  const int64_t now = esp_timer_get_time();
  if (now < nextCheck) return;
  nextCheck = now + 1000000;
  StoreLock lock;
  if (clockSeconds) rememberDay(esp_timer_get_time());
}

bool renderOfflineTable(PlannerView& view, uint8_t* pixels, bool keepSelection) {
  if (!storeMutex) return false;
  StoreLock lock;
  view.pending = outbox.size();
  view.needsClarification = needsClarification;
  if (!hasCatalog) return false;
  File file = LittleFS.open(CATALOG_PATH);
  if (!file) return false;
  const bool selecting = view.selection >= 0;
  const size_t headerOffset = CATALOG_PREFIX_BYTES + (selecting ? HEADER_BYTES : 0);
  memset(pixels, 0xFF, PLANNER_FRAME_BYTES);
  if (!file.seek(headerOffset) || file.read(pixels, HEADER_BYTES) != HEADER_BYTES) return false;
  int count = 0;
  for (const auto& task : catalog) {
    if (expiredTask(task) || deletedLocally(task)) continue;
    if (selecting && keepSelection && !strcmp(task.id, view.selectedTask.id)) view.selection = count;
    ++count;
  }
  view.count = count;
  view.pages = std::max(1, (count + TASKS_PER_PAGE - 1) / TASKS_PER_PAGE);
  if (selecting) {
    view.selection = std::min(view.selection, std::max(0, count - 1));
    view.page = view.selection / TASKS_PER_PAGE;
  }
  view.page = std::min(view.page, view.pages - 1);
  view.selectedTask = {};
  const int first = view.page * TASKS_PER_PAGE;
  int position = 0;
  int drawnRows = 0;
  for (size_t index = 0; index < catalog.size() && position < first + TASKS_PER_PAGE; ++index) {
    const auto& task = catalog[index];
    if (expiredTask(task) || deletedLocally(task)) continue;
    const int current = position++;
    if (current < first) continue;
    uint8_t* row = pixels + HEADER_BYTES + (current - first) * ROW_BYTES;
    if (!file.seek(taskRecordOffset(index, storedRowBytes, storedMetadataBytes) + storedMetadataBytes) ||
        file.read(row, ROW_BYTES) != ROW_BYTES) return false;
    if (storedRowBytes != ROW_BYTES) {
      completeRow(row);
    }
    ++drawnRows;
    if (current == view.selection) {
      for (size_t i = 0; i < ROW_BYTES; ++i) row[i] ^= 0xFF;
      view.selectedTask = task;
    }
  }
  for (int index = drawnRows; index < TASKS_PER_PAGE; ++index)
    completeRow(pixels + HEADER_BYTES + index * ROW_BYTES);
  return true;
}

bool canSaveRecording(size_t bytes) {
  if (!storeMutex) return false;
  StoreLock lock;
  return recordingFits(bytes);
}

bool saveRecording(const uint8_t* wav, size_t bytes) {
  if (!storeMutex) return false;
  StoreLock lock;
  if (!recordingFits(bytes)) return false;
  PendingOperation operation;
  const uint64_t mac = ESP.getEfuseMac();
  snprintf(operation.task.id, sizeof(operation.task.id), "%08lx%08lx%08lx%08lx",
           static_cast<unsigned long>(mac >> 32), static_cast<unsigned long>(static_cast<uint32_t>(mac)),
           static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
  return saveOperation(operation, wav, bytes);
}

bool saveDeletion(const CachedTask& task) {
  if (!storeMutex) return false;
  StoreLock lock;
  if (!validPlannerJobId(task.id) || outbox.size() >= MAX_PENDING_OPERATIONS ||
      LittleFS.totalBytes() - LittleFS.usedBytes() < MIN_FREE_FOR_DELETE || deletedLocally(task))
    return false;
  const bool current = std::any_of(catalog.begin(), catalog.end(), [&task](const CachedTask& item) {
    return strcmp(item.id, task.id) == 0 && item.version == task.version && !expiredTask(item);
  });
  if (!current) return false;
  PendingOperation operation;
  operation.kind = OperationKind::Delete;
  operation.task = task;
  uint8_t version[8];
  for (size_t i = 0; i < sizeof(version); ++i) version[i] = task.version >> (8 * i);
  return saveOperation(operation, version, sizeof(version));
}

bool firstPendingOperation(PendingOperation& operation) {
  StoreLock lock;
  if (outbox.empty()) return false;
  operation = outbox.front();
  return true;
}

File openPendingRecording(const PendingOperation& operation) {
  return LittleFS.open(operationPath(operation));
}

bool finishPendingOperation(const PendingOperation& operation) {
  StoreLock lock;
  if (!removeHeadOperation(operation)) return false;
  ++storeRevision;
  return true;
}

int maxCatalogBytes() { return CATALOG_HEADER_BYTES + MAX_OFFLINE_TASKS * MAX_RECORD_BYTES; }

File stageCatalog() { return LittleFS.open(STAGED_CATALOG, FILE_WRITE); }

bool installStagedCatalog(const PendingOperation* completed) {
  std::vector<CachedTask> tasks;
  bool clarification = false;
  size_t rowBytes = ROW_BYTES;
  size_t metadataBytes = DATED_METADATA_BYTES;
  if (!readCatalog(STAGED_CATALOG, tasks, clarification, rowBytes, metadataBytes)) return false;
  StoreLock lock;
  if (!LittleFS.rename(STAGED_CATALOG, CATALOG_PATH)) return false;
  catalog.swap(tasks);
  needsClarification = clarification;
  storedRowBytes = rowBytes;
  storedMetadataBytes = metadataBytes;
  hasCatalog = true;
  const bool finished = !completed || removeHeadOperation(*completed);
  ++storeRevision;
  return finished;
}

void discardStagedCatalog() {
  if (LittleFS.exists(STAGED_CATALOG)) LittleFS.remove(STAGED_CATALOG);
}
