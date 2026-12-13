// 命令行诊断：换设备 / 换固件后核对报文时用。
//
//   battery-island-cli --read    实机读一次电量，结果写入 battery-island-reading.txt
//   battery-island-cli --dump    导出候选 HID 接口与原始报告到 battery-island-dump.txt
//   battery-island-cli --help    帮助
//
// 如果 exe 同目录放了一份 BatteryIsland.ini（插件设置文件的副本），
// 会连带里面的自定义设备一起试，方便换设备时核对报文。

#include <windows.h>

#include <set>
#include <string>
#include <utility>
#include <vector>

#include "settings.h"
#include "hid.h"
#include "util.h"

namespace {

std::wstring ExeDir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring text = path;
    const size_t pos = text.find_last_of(L'\\');
    return pos == std::wstring::npos ? L"." : text.substr(0, pos);
}

void Print(const std::wstring& text) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    if (!WriteConsoleW(out, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr)) {
        // 被重定向到文件时退化成 UTF-8 输出。
        const std::string utf8 = ToUtf8(text);
        WriteFile(out, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

std::wstring Probe(const Settings& cfg) {
    std::wstring out;
    const auto candidates = hid::FindCandidates(cfg.extra);
    out += Format(L"候选接口：%zu 个\n", candidates.size());

    std::set<std::pair<uint16_t, uint16_t>> done;
    for (const auto& candidate : candidates) {
        const auto group = std::make_pair(candidate.vid, candidate.pid);
        if (done.count(group)) continue;

        out += L"\n接口 " + candidate.Label() + L"\n";
        hid::Reading reading;
        std::wstring error;
        hid::ReadOptions opts;
        opts.fast_path = false;
        opts.collect_diag = true;
        if (hid::ReadBattery(candidate, reading, error, opts) == hid::ReadStatus::Ok) {
            done.insert(group);
            out += Format(
                L"  读取成功：电量 %d%%  充电原始值 %d\n"
                L"  协议=%s vid=%04X pid=%04X 固件=%u 标志=0x%02X 帧长=%zuB 载荷取反=%d\n"
                L"  响应帧：%s\n",
                reading.battery, reading.charging,
                candidate.protocol == hid::Protocol::AulaRaw ? L"AulaRaw" : L"Feature",
                reading.vid, reading.pid, reading.firmware, reading.flags, reading.frame_len,
                reading.inverted ? 1 : 0, reading.raw.c_str());
        } else {
            out += L"  读取失败：" + error + L"\n";
        }
    }

    out += L"\n===== 原始报告（单次，无重试）=====\n";
    out += hid::Dump(cfg.extra);
    return out;
}

std::wstring Timestamp() {
    SYSTEMTIME now;
    GetLocalTime(&now);
    return Format(L"%04d-%02d-%02d %02d:%02d:%02d", now.wYear, now.wMonth, now.wDay, now.wHour,
                  now.wMinute, now.wSecond);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    bool want_read = false;
    bool want_dump = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--read") == 0) want_read = true;
        else if (wcscmp(argv[i], L"--dump") == 0) want_dump = true;
    }

    if (!want_read && !want_dump) {
        Print(L"电量岛 · HID 诊断\n\n"
              L"--read    实机读取一次电量，结果写入 battery-island-reading.txt\n"
              L"--dump    导出 HID 候选接口与原始报告到 battery-island-dump.txt\n"
              L"--help    显示本帮助\n\n"
              L"设置：与插件共用，在 TrafficMonitor 的「插件选项」里改\n"
              L"插件本体：把 BatteryIsland.dll 放进 TrafficMonitor 的 plugins 目录\n");
        return 0;
    }

    const std::wstring dir = ExeDir();
    // 命令行工具读 exe 同目录的 ini（插件那份在 TrafficMonitor 的插件配置目录里）；
    // 没有就按默认值跑，不凭空造文件。
    Settings settings;
    const std::wstring settings_path = dir + L"\\BatteryIsland.ini";
    if (GetFileAttributesW(settings_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        settings = Settings::LoadFrom(settings_path);
    }

    const std::wstring body = want_read ? Probe(settings) : hid::Dump(settings.extra);
    const std::wstring report =
        L"电量岛 HID 诊断 · " + Timestamp() + L"\n模式：" +
        (want_read ? L"--read（含重试读取）" : L"--dump（单次原始报告）") + L"\n\n" + body + L"\n";

    Print(report);

    const std::wstring name = want_read ? L"battery-island-reading.txt"
                                        : L"battery-island-dump.txt";
    const std::wstring path = dir + L"\\" + name;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        const std::string utf8 = ToUtf8(report);
        DWORD written = 0;
        WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        CloseHandle(file);
        Print(L"\n已写入 " + path + L"\n");
    }
    return 0;
}
