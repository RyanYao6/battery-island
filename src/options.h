// 插件选项对话框。
#pragma once

#include <windows.h>

struct Settings;

/// 显示「电量岛 · 选项」。返回 true 表示用户点了「确定」（`settings` 已被更新）。
bool ShowSettingsDialog(HWND parent, Settings& settings);
