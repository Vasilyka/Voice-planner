#pragma once
#include <string.h>

enum class PlannerJobState { Invalid, Queued, Processing, Done, Failed, NeedsConfiguration };

inline bool validPlannerJobId(const char* id) {
  if (!id || strlen(id) != 32) return false;
  for (const char* p = id; *p; ++p)
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
  return true;
}

inline PlannerJobState plannerJobState(const char* state) {
  if (!state) return PlannerJobState::Invalid;
  if (!strcmp(state, "queued")) return PlannerJobState::Queued;
  if (!strcmp(state, "processing")) return PlannerJobState::Processing;
  if (!strcmp(state, "done")) return PlannerJobState::Done;
  if (!strcmp(state, "failed")) return PlannerJobState::Failed;
  if (!strcmp(state, "needs_configuration")) return PlannerJobState::NeedsConfiguration;
  return PlannerJobState::Invalid;
}

inline bool validPlannerAck(const char* status, const char* id, const char* state) {
  return status && !strcmp(status, "ok") && validPlannerJobId(id) &&
         plannerJobState(state) != PlannerJobState::Invalid;
}
