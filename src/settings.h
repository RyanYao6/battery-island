// 插件设置：界面在「插件选项」对话框里，落盘用 TrafficMonitor 推荐的插件配置目录
// （OnExtenedInfo 的 EI_CONFIG_DIR 参数）下的一份 ini，由插件自己维护。
//
// 这个 ini 不是给用户手改的——用户改设置走对话框；文件只保证插件重启后能读回来。
#pragma once

#include <string>
#include <vector>

#include "hid.h"

struct Settings {
    unsigned refresh_secs = 30;  // 5..3600
    bool demo = false;
    std::vector<hid::ExtraDevice> extra;

    bool operator==(const Settings& o) const {
        return refresh_secs == o.refresh_secs && demo == o.demo && extra == o.extra;
    }
    bool operator!=(const Settings& o) const { return !(*this == o); }

    /// 从插件配置目录读；文件不存在时按默认值并写出一份。
    static Settings Load();
    /// 从指定文件读（命令行工具用，不写文件）。
    static Settings LoadFrom(const std::wstring& path);
    void Save() const;
};

/// TrafficMonitor 通过 EI_CONFIG_DIR 传来的插件目录（以 \ 结尾）。
void SetConfigDir(const std::wstring& dir);

/// 没有收到 EI_CONFIG_DIR 时退回 exe 目录。
std::wstring ConfigDir();
std::wstring SettingsFilePath();
std::wstring LogFilePath();
