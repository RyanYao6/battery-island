// 电量岛 · TrafficMonitor 插件
//
// 把 2.4G 无线外设（鼠标 / 键盘 / 耳机）的剩余电量做成 TrafficMonitor 的显示项目：
// 任务栏上直接显示「鼠标 85%」，鼠标悬停还能看到每台设备的明细。
//
// 线程模型：
//   * DataRequired() 由 TrafficMonitor 的采集线程每隔约 1 秒调用一次，这里只做
//     「拷一份快照 + 格式化字符串」，绝不能碰 HID；
//   * 真正的读取在插件自己的轮询线程里（默认 30 秒一次），一次失败重试要几秒，
//     放主线程会拖住整个任务栏刷新。
//
// 设置走「插件选项」对话框（options.cpp），落盘在 TrafficMonitor 分配的插件配置目录。

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "app_state.h"
#include "hid.h"
#include "icon.h"
#include "options.h"
#include "plugin_api.h"
#include "settings.h"
#include "util.h"

extern "C" __declspec(dllexport) ITMPlugin* TMPluginGetInstance();

namespace {

constexpr int kItemCount = 4;

HMODULE g_module = nullptr;  // 本 DLL 的句柄（对话框资源在这里）
std::mutex g_log_mutex;

/// 极简日志。插件跑在别人的进程里，出问题时这份文件是唯一的线索。
void Log(const std::wstring& message) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    const std::wstring path = LogFilePath();
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 512 * 1024) {  // 别把磁盘写满
        CloseHandle(file);
        return;
    }

    SYSTEMTIME now;
    GetLocalTime(&now);
    const std::wstring line =
        Format(L"[%04d-%02d-%02d %02d:%02d:%02d] ", now.wYear, now.wMonth, now.wDay, now.wHour,
               now.wMinute, now.wSecond) +
        message + L"\r\n";
    const std::string utf8 = ToUtf8(line);
    DWORD written = 0;
    WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(file);
}

// ------------------------------------------------------------------ 设备模型

enum class DeviceKind { Mouse, Keyboard, Headset, Other };

struct DeviceState {
    std::wstring name;
    DeviceKind kind = DeviceKind::Mouse;
    int battery = -1;  // -1 = 没有读数
    bool charging = false;
    bool connected = false;
};

struct Snapshot {
    std::vector<DeviceState> devices;
    bool has_updated = false;
    SYSTEMTIME updated{};
    std::wstring note;

    int MinBattery(DeviceKind kind) const {
        int best = -1;
        for (const auto& d : devices) {
            if (!d.connected || d.kind != kind || d.battery < 0) continue;
            if (best < 0 || d.battery < best) best = d.battery;
        }
        return best;
    }

    int MinBatteryAny() const {
        int best = -1;
        for (const auto& d : devices) {
            if (!d.connected || d.battery < 0) continue;
            if (best < 0 || d.battery < best) best = d.battery;
        }
        return best;
    }
};

std::wstring ToUpper(const std::wstring& text) {
    std::wstring out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towupper(c)); });
    return out;
}

std::wstring TrimW(const std::wstring& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && iswspace(text[begin])) ++begin;
    while (end > begin && iswspace(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

/// 选项里显式命名的设备优先用自定义名；否则按产品名猜类型。
void DisplayFor(const hid::Candidate& c, std::wstring& name, DeviceKind& kind) {
    kind = c.keyboard ? DeviceKind::Keyboard : DeviceKind::Mouse;
    if (!c.display_name.empty()) {
        name = TrimW(c.display_name);
        return;
    }
    const std::wstring upper = ToUpper(c.product);
    if (upper.find(L"L7") != std::wstring::npos || upper.find(L"MCHOSE") != std::wstring::npos ||
        upper.find(L"MC_") != std::wstring::npos) {
        name = L"迈从 L7 Pro";
        kind = DeviceKind::Mouse;
        return;
    }
    if (upper.find(L"KEYBOARD") != std::wstring::npos || upper.find(L"KBD") != std::wstring::npos) {
        kind = DeviceKind::Keyboard;
    } else if (upper.find(L"HEADSET") != std::wstring::npos ||
               upper.find(L"HEADPHONE") != std::wstring::npos ||
               upper.find(L"EARPHONE") != std::wstring::npos) {
        kind = DeviceKind::Headset;
    }
    name = TrimW(c.product);
    if (name.empty()) name = L"2.4G 设备";
}

Snapshot DemoSnapshot() {
    Snapshot snap;
    snap.devices.push_back({L"魔刃 X", DeviceKind::Mouse, 90, false, true});
    snap.devices.push_back({L"夜魔", DeviceKind::Keyboard, 100, false, true});
    snap.devices.push_back({L"赛睿耳机", DeviceKind::Headset, -1, false, false});
    GetLocalTime(&snap.updated);
    snap.has_updated = true;
    snap.note = L"演示模式：未访问硬件，全部为示例数据。";
    return snap;
}

Snapshot PlaceholderSnapshot(const std::wstring& reason) {
    Snapshot snap;
    snap.devices.push_back({L"迈从 L7 Pro", DeviceKind::Mouse, -1, false, false});
    snap.note = reason;
    return snap;
}

Snapshot PollOnce(const Settings& settings) {
    if (settings.demo) return DemoSnapshot();

    const auto candidates = hid::FindCandidates(settings.extra);
    Snapshot snap;
    std::vector<std::wstring> notes;
    std::set<std::pair<uint16_t, uint16_t>> done_groups;
    std::set<std::wstring> seen;

    for (const auto& candidate : candidates) {
        // 同一个接收器会枚举出多个 HID 集合（实机 L7 Pro 有 5 个），
        // 某组读成功后其余集合不必再试，省掉几次注定失败的 8 连重试。
        const auto group = std::make_pair(candidate.vid, candidate.pid);
        if (done_groups.count(group)) continue;

        hid::Reading reading;
        std::wstring error;
        if (!hid::ReadBattery(candidate, reading, error)) {
            notes.push_back(L"--  " + candidate.Label() + L" → " + error);
            continue;
        }

        done_groups.insert(group);
        const std::wstring dedup =
            Format(L"%04X:%04X:%04X", candidate.vid, candidate.pid, reading.pid);
        if (!seen.insert(dedup).second) continue;

        DeviceState device;
        DisplayFor(candidate, device.name, device.kind);
        device.battery = reading.battery;
        // 状态值约定：2 = 放电，4 = 满电，3 = 充电中。
        device.charging = reading.charging != 0 && reading.charging != 2 && reading.charging != 4;
        device.connected = true;
        snap.devices.push_back(device);

        notes.push_back(Format(L"OK  %s → %d%%（充电=%d）", candidate.Label().c_str(),
                               reading.battery, reading.charging));
    }

    if (snap.devices.empty()) {
        const std::wstring reason =
            candidates.empty()
                ? L"未发现 2.4G 接收器（迈从 5253/3837、狼蛛 05AC:024F）"
                : L"接收器已发现，但设备未响应电量查询（可能已关机 / 休眠 / 被厂商驱动占用）";
        Snapshot empty = PlaceholderSnapshot(reason);
        std::wstring joined;
        for (const auto& note : notes) joined += L"\n" + note;
        empty.note = reason + joined;
        return empty;
    }

    GetLocalTime(&snap.updated);
    snap.has_updated = true;
    std::wstring joined;
    for (const auto& note : notes) joined += L"\n" + note;
    snap.note = Format(L"候选接口 %zu 个", candidates.size()) + joined;
    return snap;
}

// ------------------------------------------------------------------ 输出缓冲

void Publish(const Snapshot& snap);

/// 双缓冲宽字符串：采集线程只写非当前槽位，写完再切换。
/// 接口返回的 `const wchar_t*` 会被主程序在绘制时直接读，不能返回一份随时会被改写的地址。
template <size_t N>
struct Cell {
    wchar_t buffers[2][N] = {};
    std::atomic<int> active{0};

    void Set(const std::wstring& text) {
        const int next = active.load(std::memory_order_relaxed) ^ 1;
        wcsncpy_s(buffers[next], text.c_str(), _TRUNCATE);
        active.store(next, std::memory_order_release);
    }

    const wchar_t* Get() const { return buffers[active.load(std::memory_order_acquire)]; }
};

/// TrafficMonitor 每秒调一次 DataRequired。数值由轮询线程自己发布，
/// 这里只在「设置刚变过」时才重新格式化，平时一次原子读就返回。
std::atomic<bool> g_need_publish{true};

Cell<32> g_value[kItemCount];
Cell<512> g_tooltip;
std::atomic<int> g_numbers[kItemCount] = {{-1}, {-1}, {-1}, {-1}};
std::atomic<bool> g_hide_percent{false};
std::atomic<bool> g_space_unit{false};


// ------------------------------------------------------------------ 轮询线程

class Poller {
public:
    void Start() {
        if (started_) return;
        started_ = true;
        thread_ = std::thread([this] { Run(); });
    }

    /// 换设置并立刻重扫一次（选项对话框点「确定」、或 EI_CONFIG_DIR 刚到时）。
    void SetSettings(const Settings& settings) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            settings_ = settings;
            refresh_ = true;
        }
        cv_.notify_all();
    }

    void Refresh() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            refresh_ = true;
        }
        cv_.notify_all();
    }

    /// try_lock：宁可这一秒不刷新，也不阻塞 TrafficMonitor 的采集线程。
    bool Get(Snapshot& out) {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        out = snapshot_;
        return true;
    }

private:
    void Run() {
        std::vector<DeviceState> last_good;
        SYSTEMTIME last_at{};
        bool logged = false;

        for (;;) {
            Settings settings;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                settings = settings_;
            }
            settings.refresh_secs = (std::min)((std::max)(settings.refresh_secs, 5u), 3600u);

            Snapshot snap = PollOnce(settings);

            if (!settings.demo) {
                const bool any_online =
                    std::any_of(snap.devices.begin(), snap.devices.end(),
                                [](const DeviceState& d) { return d.connected; });
                if (any_online) {
                    last_good.clear();
                    for (const auto& d : snap.devices) {
                        if (d.connected) last_good.push_back(d);
                    }
                    last_at = snap.updated;
                    if (!logged) {
                        logged = true;
                        Log(L"首次读数成功\n" + snap.note);
                    }
                } else if (!last_good.empty()) {
                    // 设备休眠时保留上次读数，任务栏上的数字不会突然变成「--」。
                    snap.devices = last_good;
                    for (auto& d : snap.devices) d.connected = false;
                    snap.updated = last_at;
                    snap.has_updated = true;
                    snap.note += L"\n设备未响应，保留上次读数（可能已休眠或关机）。";
                }
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_ = snap;
            }
            // 自己顺手刷新一次数值：宿主即使暂时不调 DataRequired，
            // 任务栏上的数字也不会停在「--」。
            Publish(snap);

            std::unique_lock<std::mutex> lock(mutex_);
            const unsigned secs = (std::min)((std::max)(settings_.refresh_secs, 5u), 3600u);
            cv_.wait_for(lock, std::chrono::seconds(secs), [this] { return refresh_; });
            refresh_ = false;
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    Settings settings_;
    Snapshot snapshot_;
    bool refresh_ = false;
    bool started_ = false;
    std::thread thread_;
};

Poller g_poller;
std::once_flag g_start_once;
Settings g_settings;
std::mutex g_settings_mutex;

Settings CurrentSettings() {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    return g_settings;
}

// ------------------------------------------------------------------ 文本

// 名字给「显示设置」列表看，说明这一项的含义；任务栏里的短标签用 kItemLabel。
const wchar_t* const kItemName[kItemCount] = {L"鼠标电量", L"键盘电量", L"耳机电量",
                                              L"外设最低电量"};
// 这些 ID 会写进 TrafficMonitor 的 config.ini，改了等于丢掉用户已有的显示项配置。
const wchar_t* const kItemId[kItemCount] = {L"battery_island_mouse", L"battery_island_keyboard",
                                            L"battery_island_headset", L"battery_island_all"};
const wchar_t* const kItemLabel[kItemCount] = {L"鼠标", L"键盘", L"耳机", L"外设电量"};

/// 数值列的宽度按样本文本量，取最长形态，实际数值不会超出。
const wchar_t* SampleText() {
    if (g_hide_percent.load(std::memory_order_relaxed)) return L"100";
    if (g_space_unit.load(std::memory_order_relaxed)) return L"100 %";
    return L"100%";
}

/// `85%` / `85 %` / `85`，跟随主程序的百分号与空格设置。
std::wstring ValueText(int value, bool hide_percent, bool space) {
    if (value < 0) return L"--";
    const wchar_t* separator = (space && !hide_percent) ? L" " : L"";
    const wchar_t* unit = hide_percent ? L"" : L"%";
    return Format(L"%d%s%s", value, separator, unit);
}

std::wstring StatusText(const DeviceState& d) {
    if (!d.connected) return d.battery >= 0 ? L"上次读数" : L"未连接";
    return d.charging ? L"充电中" : L"已连接";
}

std::wstring TooltipText(const Snapshot& snap, bool hide_percent, bool space) {
    std::vector<const DeviceState*> online;
    for (const auto& d : snap.devices) {
        if (d.connected) online.push_back(&d);
    }
    if (online.empty()) return L"电量岛：未发现可读数的 2.4G 外设";

    std::wstring text = Format(L"电量岛 · %zu 台在线", online.size());
    for (size_t i = 0; i < online.size() && i < 5; ++i) {
        const DeviceState& d = *online[i];
        text += L"\r\n" + d.name + L" " + ValueText(d.battery, hide_percent, space) + L"（" +
                StatusText(d) + L"）";
    }
    if (snap.has_updated) {
        text += Format(L"\r\n更新 %02d:%02d:%02d", snap.updated.wHour, snap.updated.wMinute,
                       snap.updated.wSecond);
    }
    return text;
}

std::mutex g_publish_mutex;

void Publish(const Snapshot& snap) {
    // 采集线程和宿主的采集线程都会调，串行化，免得两个线程交错翻转双缓冲。
    std::lock_guard<std::mutex> publish_lock(g_publish_mutex);
    const bool hide = g_hide_percent.load(std::memory_order_relaxed);
    const bool space = g_space_unit.load(std::memory_order_relaxed);

    const DeviceKind kinds[3] = {DeviceKind::Mouse, DeviceKind::Keyboard, DeviceKind::Headset};
    for (int i = 0; i < 3; ++i) {
        const int value = snap.MinBattery(kinds[i]);
        g_numbers[i].store(value, std::memory_order_relaxed);
        g_value[i].Set(ValueText(value, hide, space));
    }
    const int lowest = snap.MinBatteryAny();
    g_numbers[3].store(lowest, std::memory_order_relaxed);
    g_value[3].Set(ValueText(lowest, hide, space));

    g_tooltip.Set(TooltipText(snap, hide, space));
}

/// 主程序在第一次 DataRequired 之前就会来取数值；先填「--」，
/// 免得任务栏上出现一块空白（看起来像插件坏了）。
void InitTexts() {
    static std::once_flag once;
    std::call_once(once, [] {
        for (int i = 0; i < kItemCount; ++i) g_value[i].Set(L"--");
        g_tooltip.Set(L"电量岛：正在读取外设电量…");
    });
}

void StartPolling() {
    std::call_once(g_start_once, [] {
        const Settings settings = CurrentSettings();
        Log(Format(L"启动轮询：间隔 %u 秒，demo=%d，额外设备 %zu 个", settings.refresh_secs,
                   settings.demo ? 1 : 0, settings.extra.size()));
        g_poller.Start();
    });
}

// ------------------------------------------------------------------ 显示项目

class CItem : public IPluginItem {
public:
    explicit CItem(int index) : index_(index) {}

    const wchar_t* GetItemName() const override { return kItemName[index_]; }
    const wchar_t* GetItemId() const override { return kItemId[index_]; }
    const wchar_t* GetItemLableText() const override { return kItemLabel[index_]; }
    const wchar_t* GetItemValueText() const override { return g_value[index_].Get(); }

    const wchar_t* GetItemValueSampleText() const override { return SampleText(); }

    /// 用户在任务栏窗口里打开「显示状态条」时，电量画成背后的进度条。
    int IsDrawResourceUsageGraph() const override { return 1; }

    float GetResourceUsageGraphValue() const override {
        const int value = g_numbers[index_].load(std::memory_order_relaxed);
        return value < 0 ? 0.0f : value / 100.0f;
    }

private:
    int index_;
};

// ------------------------------------------------------------------ 插件本体

class CPlugin : public ITMPlugin {
public:
    IPluginItem* GetItem(int index) override {
        if (index < 0 || index >= kItemCount) return nullptr;
        return &items_[index];
    }

    void DataRequired() override {
        StartPolling();
        if (!g_need_publish.exchange(false, std::memory_order_acq_rel)) return;
        Snapshot snap;
        if (g_poller.Get(snap)) Publish(snap);
    }

    const wchar_t* GetInfo(PluginInfoIndex index) override {
        switch (index) {
            case TMI_NAME:
                return L"电量岛";
            case TMI_DESCRIPTION:
                return L"在任务栏显示 2.4G 无线鼠标 / 键盘 / 耳机的剩余电量"
                       L"（迈从 L7 Pro、狼蛛 F98 Pro 等）";
            case TMI_AUTHOR:
                return L"RyanYao6";
            case TMI_COPYRIGHT:
                return L"MIT License © 2026 RyanYao6";
            case TMI_VERSION:
                return L"1.1.0";
            case TMI_URL:
                return L"https://github.com/RyanYao6/battery-island";
            default:
                return L"";
        }
    }

    const wchar_t* GetTooltipInfo() override { return g_tooltip.Get(); }

    void OnInitialize(ITrafficMonitor* app) override {
        (void)app;
        Log(L"已被 TrafficMonitor 加载");
        // 宿主加载插件后不一定马上要数据（用户还没勾选显示项目），
        // 这里就先起轮询，勾上的那一刻数值已经是熟的。
        StartPolling();
    }

    void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) override {
        if (index == EI_CONFIG_DIR && data) {
            SetConfigDir(data);
            const Settings settings = Settings::Load();
            {
                std::lock_guard<std::mutex> lock(g_settings_mutex);
                g_settings = settings;
            }
            Log(Format(L"插件目录 %s，间隔 %u 秒，demo=%d，额外设备 %zu 个", ConfigDir().c_str(),
                       settings.refresh_secs, settings.demo ? 1 : 0, settings.extra.size()));
            // 轮询线程可能已经用默认参数跑起来了，这里把磁盘上的设置同步过去。
            g_poller.SetSettings(settings);
        } else if (index == EI_TASKBAR_WND_NOT_SHOW_PERCENT) {
            g_hide_percent.store(data && data[0] == L'1', std::memory_order_relaxed);
            g_need_publish.store(true, std::memory_order_release);
        } else if (index == EI_TASKBAR_WND_SPERATE_WITH_SPACE) {
            g_space_unit.store(data && data[0] == L'1', std::memory_order_relaxed);
            g_need_publish.store(true, std::memory_order_release);
        }
    }

    OptionReturn ShowOptionsDialog(void* hParent) override {
        Settings current = CurrentSettings();
        if (!ShowSettingsDialog(static_cast<HWND>(hParent), current)) return OR_OPTION_UNCHANGED;
        ApplySettings(current);
        return OR_OPTION_CHANGED;
    }

    /// 图标必须是 16px：TrafficMonitor 按**原始尺寸**把它放进右键菜单的「电量岛」那一项，
    /// 不做缩放，给 32px 会把整行撑高，和其它菜单项对不齐。
    void* GetPluginIcon() override {
        static HICON icon = [] {
            const int value = g_numbers[3].load(std::memory_order_relaxed);
            return CreateBatteryIcon(value, 16);
        }();
        return icon;
    }

    /// 注意只放主程序没有的命令：TrafficMonitor 的插件子菜单里自带「插件信息」「插件选项」，
    /// 这里再加一条同名命令就会重复。
    int GetCommandCount() override { return 2; }

    const wchar_t* GetCommandName(int index) override {
        switch (index) {
            case 0:
                return L"立即刷新电量";
            case 1:
                return L"打开日志";
            default:
                return nullptr;
        }
    }

    void OnPluginCommand(int index, void* hWnd, void* para) override {
        (void)hWnd;
        (void)para;
        switch (index) {
            case 0:
                StartPolling();
                g_poller.Refresh();
                Log(L"手动刷新");
                break;
            case 1:
                OpenInNotepad(LogFilePath());
                break;
            default:
                break;
        }
    }

private:
    static void OpenInNotepad(const std::wstring& path) {
        std::wstring command = L"notepad.exe \"" + path + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                           &startup, &process)) {
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            Log(L"打开 " + path);
        } else {
            Log(L"打开失败 " + path);
        }
    }

    CItem items_[kItemCount] = {CItem(0), CItem(1), CItem(2), CItem(3)};
};

CPlugin g_plugin;

/// 把 DLL 钉在进程里。
///
/// 轮询线程跑在 DLL 里，TrafficMonitor 退出时会 FreeLibrary 所有插件；如果代码段
/// 被卸载而线程还没结束，就会在退出瞬间崩。加 PIN 标志后系统不会真的卸载，
/// 代价只是一次进程级「泄漏」，进程结束自动回收。
void PinModule() {
    static std::once_flag once;
    std::call_once(once, [] {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&TMPluginGetInstance), &module);
        g_module = module;
        Log(L"固定模块句柄");
    });
}

}  // namespace

// ------------------------------------------------------------------ 给界面层用的接口

HMODULE PluginModule() { return g_module; }

std::wstring StatusLine() {
    Snapshot snap;
    if (!g_poller.Get(snap)) return L"正在读取设备…";

    std::wstring text;
    for (const auto& d : snap.devices) {
        if (!d.connected) continue;
        if (!text.empty()) text += L"、";
        text += d.name + L" " + Format(L"%d%%", (std::max)(d.battery, 0)) + L"（" + StatusText(d) +
                L"）";
    }
    if (text.empty()) return L"未发现设备：确认接收器插好，或点「立即刷新」重试";
    return L"当前：" + text;
}

void RequestRefresh() {
    StartPolling();
    g_poller.Refresh();
}

void ApplySettings(const Settings& settings) {
    settings.Save();
    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        g_settings = settings;
    }
    Log(Format(L"保存设置：间隔 %u 秒，demo=%d，额外设备 %zu 个", settings.refresh_secs,
               settings.demo ? 1 : 0, settings.extra.size()));
    StartPolling();
    g_poller.SetSettings(settings);
    g_need_publish.store(true, std::memory_order_release);
}

extern "C" __declspec(dllexport) ITMPlugin* TMPluginGetInstance() {
    PinModule();
    InitTexts();
    return &g_plugin;
}
