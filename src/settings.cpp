#include "settings.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <mutex>

#include "util.h"

namespace {

constexpr wchar_t kFileName[] = L"BatteryIsland.ini";

std::mutex g_dir_mutex;
std::wstring g_dir;

std::wstring ExeDir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring text = path;
    const size_t pos = text.find_last_of(L'\\');
    return pos == std::wstring::npos ? L"." : text.substr(0, pos);
}

/// WritePrivateProfileStringW 只在「文件本身是 Unicode」时才写 Unicode，
/// 新建文件默认是 ANSI（中文名会落到 GBK）。所以先把 BOM 写进去。
void EnsureUnicodeFile(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const unsigned char bom[] = {0xFF, 0xFE, L'\r', 0x00, L'\n', 0x00};
    DWORD written = 0;
    WriteFile(file, bom, sizeof(bom), &written, nullptr);
    CloseHandle(file);
}

/// `vid:pid:page:名称`，page 为空表示不限制；名称里允许再出现冒号。
std::wstring EncodeDevice(const hid::ExtraDevice& device) {
    wchar_t buffer[512];
    if (device.has_usage_page) {
        swprintf_s(buffer, L"%04X:%04X:%04X:%s", device.vid, device.pid, device.usage_page,
                   device.name.c_str());
    } else {
        swprintf_s(buffer, L"%04X:%04X::%s", device.vid, device.pid, device.name.c_str());
    }
    return buffer;
}

bool ParseNumber(const std::wstring& text, unsigned& out) {
    std::wstring trimmed;
    for (wchar_t c : text) {
        if (!iswspace(c)) trimmed.push_back(c);
    }
    // 文件里存的是不带前缀的十六进制（EncodeDevice 用 %04X 写），这里按 16 进制读；
    // 顺手容忍手写时带的 0x 前缀。
    if (trimmed.size() > 2 && trimmed[0] == L'0' && (trimmed[1] == L'x' || trimmed[1] == L'X')) {
        trimmed = trimmed.substr(2);
    }
    if (trimmed.empty()) return false;
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(trimmed.c_str(), &end, 16);
    if (errno != 0 || end == trimmed.c_str() || *end != L'\0' || value > 0xFFFF) return false;
    out = static_cast<unsigned>(value);
    return true;
}

bool DecodeDevice(const std::wstring& text, hid::ExtraDevice& out) {
    // 按前三个冒号切分：vid : pid : page : 名称（名称可含冒号）
    size_t first = text.find(L':');
    if (first == std::wstring::npos) return false;
    size_t second = text.find(L':', first + 1);
    if (second == std::wstring::npos) return false;
    size_t third = text.find(L':', second + 1);
    if (third == std::wstring::npos) return false;

    unsigned vid = 0;
    unsigned pid = 0;
    if (!ParseNumber(text.substr(0, first), vid) || !ParseNumber(text.substr(first + 1, second - first - 1), pid))
        return false;

    out.vid = static_cast<uint16_t>(vid);
    out.pid = static_cast<uint16_t>(pid);
    out.name = text.substr(third + 1);

    const std::wstring page = text.substr(second + 1, third - second - 1);
    unsigned page_value = 0;
    out.has_usage_page = ParseNumber(page, page_value);
    if (out.has_usage_page) out.usage_page = static_cast<uint16_t>(page_value);
    return true;
}

}  // namespace

void SetConfigDir(const std::wstring& dir) {
    std::lock_guard<std::mutex> lock(g_dir_mutex);
    g_dir = dir;
}

std::wstring ConfigDir() {
    std::lock_guard<std::mutex> lock(g_dir_mutex);
    if (!g_dir.empty()) return g_dir;
    return ExeDir();
}

std::wstring SettingsFilePath() {
    std::wstring dir = ConfigDir();
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    return dir + kFileName;
}

std::wstring LogFilePath() {
    std::wstring dir = ConfigDir();
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    return dir + L"battery-island.log";
}

Settings Settings::Load() {
    const std::wstring path = SettingsFilePath();
    EnsureUnicodeFile(path);
    return LoadFrom(path);
}

Settings Settings::LoadFrom(const std::wstring& path) {
    Settings settings;
    const unsigned secs = GetPrivateProfileIntW(L"general", L"refresh_secs", 30, path.c_str());
    settings.refresh_secs = (std::min)((std::max)(secs, 5u), 3600u);
    settings.demo = GetPrivateProfileIntW(L"general", L"demo", 0, path.c_str()) != 0;

    const int count = GetPrivateProfileIntW(L"devices", L"count", 0, path.c_str());
    for (int i = 1; i <= count && i <= 32; ++i) {
        wchar_t key[16];
        swprintf_s(key, L"%d", i);
        wchar_t buffer[512] = {};
        GetPrivateProfileStringW(L"devices", key, L"", buffer, 512, path.c_str());
        hid::ExtraDevice device;
        if (DecodeDevice(buffer, device)) settings.extra.push_back(device);
    }
    return settings;
}

void Settings::Save() const {
    const std::wstring path = SettingsFilePath();
    EnsureUnicodeFile(path);

    WritePrivateProfileStringW(L"general", L"refresh_secs",
                               std::to_wstring((std::min)((std::max)(refresh_secs, 5u), 3600u)).c_str(),
                               path.c_str());
    WritePrivateProfileStringW(L"general", L"demo", demo ? L"1" : L"0", path.c_str());

    WritePrivateProfileStringW(L"devices", L"count", std::to_wstring(extra.size()).c_str(),
                               path.c_str());
    for (size_t i = 0; i < extra.size(); ++i) {
        wchar_t key[16];
        swprintf_s(key, L"%d", static_cast<int>(i + 1));
        WritePrivateProfileStringW(L"devices", key, EncodeDevice(extra[i]).c_str(), path.c_str());
    }
    // 清掉上一次留下的多余条目。
    for (int i = static_cast<int>(extra.size()) + 1; i <= static_cast<int>(extra.size()) + 8; ++i) {
        wchar_t key[16];
        swprintf_s(key, L"%d", i);
        WritePrivateProfileStringW(L"devices", key, nullptr, path.c_str());
    }
}
