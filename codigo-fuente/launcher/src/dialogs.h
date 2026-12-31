#pragma once

#include "ui.h"

// The windows of the launcher that ask or tell something. Defined in app.cpp.
bool begin_dialog(const char* name, bool wanted);
void end_dialog();
