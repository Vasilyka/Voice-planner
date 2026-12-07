#pragma once
#include <stdint.h>

bool beginPlannerClient(const char* voiceUrl, const char* caCertificate = nullptr,
                        const char* accessToken = nullptr);
void wakePlannerClient();
bool plannerUploading();
bool plannerServerOnline();
const char* takePlannerError();
bool takePlannerAnswer(uint8_t* pixels);
