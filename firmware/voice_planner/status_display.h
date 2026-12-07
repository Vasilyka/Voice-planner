#pragma once
#include <stdint.h>

enum class ScreenState : uint8_t {
  Ready, Recording, BufferFull, Sending, Error, Processing, Tasks, Answer
};

struct PlannerIndicators {
  uint8_t page = 1, pages = 1, pending = 0;
  bool wifi = false, server = false, clarification = false;
};

bool beginStatusDisplay();
void showStatus(ScreenState state, const char* detail, uint32_t limitSeconds);

void notifyRecordingFinished();

uint32_t showTaskTable(const uint8_t* pixels, const PlannerIndicators& indicators);
void showAnswer(const uint8_t* pixels);
uint32_t displayedTaskTable();
bool errorScreenElapsed(uint32_t requestedAt, uint32_t duration);
