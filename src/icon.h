// 插件图标：16×16 专门绘制的电池，用 4 倍超采样再缩小，边缘不会糊。
//
// 为什么不用 32px 缩小：TrafficMonitor 把图标按原始尺寸放进右键菜单的插件那一项，
// 图标一旦大于文字行高，整行就被撑高。
#pragma once

#include <windows.h>

/// `percent` < 0 表示未知电量（画一个灰点）。`size` 是边长像素，菜单图标用 16。
HICON CreateBatteryIcon(int percent, int size = 16);
