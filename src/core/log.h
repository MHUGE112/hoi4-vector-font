#pragma once

#include <string_view>

namespace hvf::log {

void Init();
void Shutdown();

void Info(std::string_view msg);
void Warn(std::string_view msg);
void Error(std::string_view msg);

void Infof(const char* fmt, ...);
void Warnf(const char* fmt, ...);
void Errorf(const char* fmt, ...);

} // namespace hvf::log
