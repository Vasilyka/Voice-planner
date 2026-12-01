#pragma once
#include <FS.h>

constexpr size_t PLANNER_FRAME_BYTES = 184 * 384 / 8;
constexpr int TASKS_PER_PAGE = 7;
constexpr unsigned MAX_OFFLINE_TASKS = 512;
constexpr unsigned MAX_PENDING_OPERATIONS = 64;

struct CachedTask {
  char id[33] = {};
  uint64_t version = 0;
  uint32_t dueDay = 0;
};

struct PlannerView {
  int page = 0, pages = 1, count = 0;
  int selection = -1;
  unsigned pending = 0;
  bool needsClarification = false;
  CachedTask selectedTask;
};

enum class OperationKind { Recording, Delete };
struct PendingOperation {
  uint32_t sequence = 0;
  OperationKind kind = OperationKind::Recording;
  CachedTask task;
};

bool beginOfflineStore();
uint32_t offlineStoreRevision();
void syncPlannerClock(uint32_t unixSeconds);
void advancePlannerDay();
bool renderOfflineTable(PlannerView& view, uint8_t* pixels, bool keepSelection);
bool canSaveRecording(size_t bytes);
bool saveRecording(const uint8_t* wav, size_t bytes);
bool saveDeletion(const CachedTask& task);

bool firstPendingOperation(PendingOperation& operation);
File openPendingRecording(const PendingOperation& operation);
bool finishPendingOperation(const PendingOperation& operation);

int maxCatalogBytes();
File stageCatalog();
bool installStagedCatalog(const PendingOperation* completed = nullptr);
void discardStagedCatalog();
