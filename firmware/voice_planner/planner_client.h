#pragma once

bool beginPlannerClient(const char* voiceUrl);
void wakePlannerClient();
bool plannerUploading();
bool plannerServerOnline();
const char* takePlannerError();
