// 电量岛 · TrafficMonitor 插件
//
// 把 2.4G 无线外设（鼠标 / 键盘 / 耳机）的剩余电量做成 TrafficMonitor 的显示项目：
// 任务栏上直接显示「鼠标 85%」，鼠标悬停还能看到每台设备的明细。
//
// 性能与节能架构：
//   * DataRequired() / GetItemValueText() / GetTooltipInfo() 全程无锁，绝不碰 HID；
//   * 后台单线程开启 EcoQoS（效率模式）与低于常规优先级，由调度器固定在能效核（E-Core）；
//   * 定时器采用 SetWaitableTimerEx（Timer Coalescing），绝不提高全局时钟分辨率；
//   * 候选 HID 路径按 PnP 事件（CM_Register_Notification）缓存与失效，常规轮询零枚举；
//   * 锁定每个接收器的可用端点，休眠时按设备指数退避，并在用户恢复输入时快速重查；
//   * 监听息屏 / 待机 / 锁屏 / 宿主未勾选显示项，不可见时彻底暂停（0 唤醒）；
//   * 全屏 3D 游戏自动降频、高回报率鼠标准备查询时避开连续移动尖峰，避免微卡顿。

#include <windows.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <powrprof.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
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

// 系统电源通知 GUID（避免引入 <initguid.h> 带来的全局链接副作用）。
constexpr GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
constexpr GUID kGuidSessionUserPresence = {
    0x3c0f4548, 0xc03f, 0x4c4d, {0xb9, 0xf2, 0x23, 0x7e, 0xde, 0x68, 0x63, 0x76}};

constexpr ULONGLONG kLastGoodMaxAgeMs = 60ULL * 60ULL * 1000ULL;  // 休眠缓存最长保留 60 分钟
constexpr ULONGLONG kMaxBackoffMs = 300ULL * 1000ULL;             // 单设备休眠退避上限 5 分钟
constexpr ULONGLONG kMaxAccessDeniedBackoffMs = 180ULL * 1000ULL;
constexpr ULONGLONG kUiIdleSuspendMs = 90ULL * 1000ULL;           // 90 秒无绘制请求则挂起轮询
constexpr ULONGLONG kPnpDebounceMs = 600ULL;                      // USB 插入多集合合并防抖
constexpr ULONGLONG kResumeDelayMs = 2500ULL;                     // 休眠唤醒后等接收器就绪
constexpr ULONGLONG kActiveMotionIdleMs = 1000ULL;                // 鼠标准备发 EP0 前的静默窗口
constexpr ULONGLONG kFullscreenMinIntervalMs = 120ULL * 1000ULL;  // 全屏游戏最低轮询间隔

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

/// 为当前后台线程启用低优先级与 EcoQoS（Windows 10/11 效率模式，调度至 E-Core）。
void EnableEfficiencyModeForCurrentThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    using SetThreadInfoFn = BOOL(WINAPI*)(HANDLE, THREAD_INFORMATION_CLASS, LPVOID, DWORD);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (!kernel32) return;
    auto fn = reinterpret_cast<SetThreadInfoFn>(GetProcAddress(kernel32, "SetThreadInformation"));
    if (!fn) return;

    THREAD_POWER_THROTTLING_STATE throttling{};
    throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    throttling.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    fn(GetCurrentThread(), ThreadPowerThrottling, &throttling, sizeof(throttling));
}

bool QueryLastInput(DWORD& last_tick, DWORD& idle_ms) {
    LASTINPUTINFO info{};
    info.cbSize = sizeof(info);
    if (!GetLastInputInfo(&info)) return false;
    last_tick = info.dwTime;
    idle_ms = GetTickCount() - info.dwTime;  // 无符号 32 位减法天然免疫 49.7 天回绕
    return true;
}

bool IsWorkstationLockedOrScreenSaver() {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (FAILED(SHQueryUserNotificationState(&state))) return false;
    return state == QUNS_NOT_PRESENT;
}

bool IsFullscreenGameActive() {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (FAILED(SHQueryUserNotificationState(&state))) return false;
    return state == QUNS_RUNNING_D3D_FULL_SCREEN;
}

// ------------------------------------------------------------------ 设备模型

enum class DeviceKind { Mouse, Keyboard, Headset, Other };

struct DeviceState {
    std::wstring name;
    DeviceKind kind = DeviceKind::Mouse;
    int battery = -1;  // -1 = 没有读数
    bool charging = false;
    bool connected = false;  // true = 实时在线；false 且 battery >= 0 表示休眠缓存读数
};

struct Snapshot {
    std::vector<DeviceState> devices;
    bool has_updated = false;
    SYSTEMTIME updated{};
    std::wstring note;

    /// 优先取实时在线设备的最低电量；若该类别全部处于休眠，回落到未过期的上次读数。
    int MinBattery(DeviceKind kind) const {
        int best_live = -1;
        int best_cached = -1;
        for (const auto& d : devices) {
            if (d.kind != kind || d.battery < 0) continue;
            if (d.connected) {
                if (best_live < 0 || d.battery < best_live) best_live = d.battery;
            } else {
                if (best_cached < 0 || d.battery < best_cached) best_cached = d.battery;
            }
        }
        return best_live >= 0 ? best_live : best_cached;
    }

    /// 全部有效设备（含休眠缓存）里的最低电量，避免低电量鼠标休眠后漏报预警。
    int MinBatteryAny() const {
        int best = -1;
        for (const auto& d : devices) {
            if (d.battery < 0) continue;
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

// 宿主 UI 活跃追踪：当用户取消勾选全部项目时，自动暂停后台轮询，勾选瞬间恢复。
std::atomic<ULONGLONG> g_last_ui_access_tick{0};
std::atomic<bool> g_ui_paused{false};

// 休眠设备用户活跃唤醒协作：仅在有设备休眠且超过冷却期时，由 DataRequired() 以 ~100ns 检查输入变化。
std::atomic<bool> g_any_sleeping{false};
std::atomic<DWORD> g_sleep_input_dwtime{0};
std::atomic<ULONGLONG> g_input_wake_cooldown_until{0};

// ------------------------------------------------------------------ 轮询引擎

using GroupKey = std::pair<uint16_t, uint16_t>;  // (vid, pid)

struct GroupRuntime {
    std::wstring good_path;  // 已验证可通信的精确 HID 路径
    int consecutive_failures = 0;
    ULONGLONG next_due_tick = 0;
    bool has_last_good = false;
    DeviceState last_good;
    ULONGLONG last_good_tick = 0;
    SYSTEMTIME last_good_time{};
    bool sleeping_waiting_input = false;
};

class Poller {
public:
    Poller() {
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        cancel_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    /// 仅在启动前初始化已落盘设置（不额外触发第二次扫描）。
    void InitSettings(const Settings& settings) {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = settings;
    }

    void Start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) return;
        started_ = true;
        g_last_ui_access_tick.store(GetTickCount64(), std::memory_order_relaxed);
        thread_ = std::thread([this] { Run(); });
    }

    /// 换设置并立刻按新参数重扫。仅在 extra 变更时失效 HID 路径缓存。
    void SetSettings(const Settings& settings) {
        bool need_wake = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool extra_changed = (settings_.extra != settings.extra);
            const bool demo_changed = (settings_.demo != settings.demo);
            const bool interval_changed = (settings_.refresh_secs != settings.refresh_secs);
            settings_ = settings;
            if (extra_changed) {
                candidates_dirty_ = true;
                force_full_probe_ = true;
                need_wake = true;
            }
            if (demo_changed || interval_changed) {
                force_poll_ = true;
                need_wake = true;
            }
        }
        if (need_wake) SignalUrgentWake();
    }

    /// 手动刷新：失效缓存并立刻执行一次完整探测（不受防抖/冷却延迟）。
    void Refresh() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            candidates_dirty_ = true;
            force_full_probe_ = true;
            force_poll_ = true;
            manual_refresh_ = true;
        }
        g_ui_paused.store(false, std::memory_order_relaxed);
        g_last_ui_access_tick.store(GetTickCount64(), std::memory_order_relaxed);
        g_input_wake_cooldown_until.store(0, std::memory_order_relaxed);
        SignalUrgentWake();
    }

    /// 宿主重新开始绘制某一项或打开设置框时唤醒挂起的轮询线程。
    void WakeFromUiPause() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            force_poll_ = true;
        }
        if (wake_event_) SetEvent(wake_event_);
    }

    /// 休眠设备检测到用户新输入时触发快速重查。
    void NotifyUserInput() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            input_wake_ = true;
        }
        if (wake_event_) SetEvent(wake_event_);
    }

    /// try_lock：宁可这一秒不刷新，也不阻塞 TrafficMonitor 的采集线程。
    bool Get(Snapshot& out) {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        out = snapshot_;
        return true;
    }

private:
    void SignalUrgentWake() {
        if (cancel_event_) SetEvent(cancel_event_);
        if (wake_event_) SetEvent(wake_event_);
    }

    static DWORD CALLBACK PnpCallback(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action,
                                      PCM_NOTIFY_EVENT_DATA, DWORD) {
        if (action != CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL &&
            action != CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {
            return ERROR_SUCCESS;
        }
        auto* self = static_cast<Poller*>(context);
        self->OnPnpChange();
        return ERROR_SUCCESS;
    }

    static ULONG CALLBACK SuspendResumeCallback(PVOID context, ULONG type, PVOID) {
        auto* self = static_cast<Poller*>(context);
        if (type == PBT_APMSUSPEND) {
            self->OnSuspend();
        } else if (type == PBT_APMRESUMEAUTOMATIC || type == PBT_APMRESUMESUSPEND) {
            self->OnResume();
        }
        return ERROR_SUCCESS;
    }

    static ULONG CALLBACK PowerSettingCallback(PVOID context, ULONG type, PVOID setting) {
        if (type != PBT_POWERSETTINGCHANGE || !setting) return ERROR_SUCCESS;
        const auto* ps = static_cast<const POWERBROADCAST_SETTING*>(setting);
        if (ps->DataLength < sizeof(DWORD)) return ERROR_SUCCESS;
        const DWORD value = *reinterpret_cast<const DWORD*>(ps->Data);
        auto* self = static_cast<Poller*>(context);

        if (IsEqualGUID(ps->PowerSetting, kGuidConsoleDisplayState)) {
            self->OnDisplayState(value != 0);
        } else if (IsEqualGUID(ps->PowerSetting, kGuidSessionUserPresence)) {
            if (value == 0) self->OnUserReturned();
        }
        return ERROR_SUCCESS;
    }

    void OnPnpChange() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            candidates_dirty_ = true;
            force_full_probe_ = true;
            pnp_debounce_until_ = GetTickCount64() + kPnpDebounceMs;
        }
        if (wake_event_) SetEvent(wake_event_);
    }

    void OnSuspend() {
        suspended_.store(true, std::memory_order_release);
        SignalUrgentWake();
    }

    void OnResume() {
        suspended_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            candidates_dirty_ = true;
            resume_until_ = GetTickCount64() + kResumeDelayMs;
            force_poll_ = true;
        }
        if (wake_event_) SetEvent(wake_event_);
    }

    void OnDisplayState(bool on) {
        const bool was_off = display_off_.exchange(!on, std::memory_order_acq_rel);
        if (!on) {
            SignalUrgentWake();
        } else if (was_off) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                force_poll_ = true;
            }
            if (wake_event_) SetEvent(wake_event_);
        }
    }

    void OnUserReturned() {
        // 用户从离开/锁屏返回时，如果有设备处于休眠或刚被锁屏跳过，立即唤醒补查。
        if (g_any_sleeping.load(std::memory_order_relaxed) ||
            locked_paused_.load(std::memory_order_relaxed)) {
            locked_paused_.store(false, std::memory_order_relaxed);
            NotifyUserInput();
        }
    }

    void RegisterSystemNotifications() {
        // 1. HID 接口插拔通知（无窗口、零轮询维护端点缓存）
        GUID hid_guid{};
        HidD_GetHidGuid(&hid_guid);
        CM_NOTIFY_FILTER filter{};
        filter.cbSize = sizeof(filter);
        filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
        filter.u.DeviceInterface.ClassGuid = hid_guid;
        pnp_registered_ =
            (CM_Register_Notification(&filter, this, &Poller::PnpCallback, &pnp_notify_) ==
             CR_SUCCESS);

        // 2. 系统待机 / 唤醒通知
        DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS suspend_params{};
        suspend_params.Callback = &Poller::SuspendResumeCallback;
        suspend_params.Context = this;
        PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &suspend_params,
                                               &suspend_notify_);

        // 3. 显示器开关与用户返回通知
        DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS setting_params{};
        setting_params.Callback = &Poller::PowerSettingCallback;
        setting_params.Context = this;
        PowerSettingRegisterNotification(&kGuidConsoleDisplayState, DEVICE_NOTIFY_CALLBACK,
                                         &setting_params, &display_notify_);
        PowerSettingRegisterNotification(&kGuidSessionUserPresence, DEVICE_NOTIFY_CALLBACK,
                                         &setting_params, &presence_notify_);
    }

    static void SetCoalescedTimer(HANDLE timer, ULONGLONG delay_ms, DWORD tolerable_ms) {
        LARGE_INTEGER due{};
        // 相对时间，100ns 单位；至少 1ms。
        const ULONGLONG clamped = (std::max)(delay_ms, 1ULL);
        due.QuadPart = -static_cast<LONGLONG>(clamped) * 10000LL;
        SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, tolerable_ms);
    }

    void WaitInfiniteOrWake(HANDLE timer) {
        if (timer) CancelWaitableTimer(timer);
        if (wake_event_) {
            WaitForSingleObject(wake_event_, INFINITE);
        } else {
            Sleep(5000);
        }
    }

    void WaitCoalesced(HANDLE timer, ULONGLONG delay_ms, DWORD tolerable_ms) {
        if (!timer || !wake_event_) {
            Sleep(static_cast<DWORD>((std::min)(delay_ms, static_cast<ULONGLONG>(60000))));
            return;
        }
        SetCoalescedTimer(timer, delay_ms, tolerable_ms);
        HANDLE handles[2] = {wake_event_, timer};
        WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    }

    /// 合并当前各分组的缓存与实时结果，生成对外发布的快照。
    Snapshot BuildSnapshot(const std::vector<hid::Candidate>& candidates,
                           const std::map<GroupKey, GroupRuntime>& groups,
                           const std::vector<std::wstring>& notes, bool collect_diag,
                           ULONGLONG now) {
        Snapshot snap;
        SYSTEMTIME latest_time{};
        ULONGLONG latest_tick = 0;

        std::set<GroupKey> ordered_keys;
        std::vector<GroupKey> key_order;
        for (const auto& c : candidates) {
            const GroupKey k{c.vid, c.pid};
            if (ordered_keys.insert(k).second) key_order.push_back(k);
        }

        for (const auto& key : key_order) {
            const auto it = groups.find(key);
            if (it == groups.end() || !it->second.has_last_good) continue;
            const GroupRuntime& rt = it->second;
            const bool is_live = (rt.consecutive_failures == 0);
            if (!is_live && (now - rt.last_good_tick > kLastGoodMaxAgeMs)) continue;

            DeviceState dev = rt.last_good;
            dev.connected = is_live;
            if (!is_live) dev.charging = false;
            snap.devices.push_back(std::move(dev));

            if (rt.last_good_tick >= latest_tick) {
                latest_tick = rt.last_good_tick;
                latest_time = rt.last_good_time;
            }
        }

        if (snap.devices.empty()) {
            const std::wstring reason =
                candidates.empty()
                    ? L"未发现 2.4G 接收器（迈从 5253/3837、狼蛛 05AC:024F）"
                    : L"接收器已发现，但设备未响应电量查询（可能已关机 / 休眠 / 被厂商驱动占用）";
            Snapshot empty = PlaceholderSnapshot(reason);
            if (collect_diag && !notes.empty()) {
                std::wstring joined;
                for (const auto& n : notes) joined += L"\n" + n;
                empty.note = reason + joined;
            }
            return empty;
        }

        snap.updated = latest_time;
        snap.has_updated = (latest_tick > 0);
        if (collect_diag) {
            std::wstring joined;
            for (const auto& n : notes) joined += L"\n" + n;
            snap.note = Format(L"候选接口 %zu 个", candidates.size()) + joined;
        }
        return snap;
    }

    void Run() {
        EnableEfficiencyModeForCurrentThread();
        RegisterSystemNotifications();

        // 线程级持久化内核对象：整个进程生命周期只创建一次，热路径零句柄开销。
        HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);

        std::vector<hid::Candidate> cached_candidates;
        std::map<GroupKey, GroupRuntime> groups;
        bool has_ever_enumerated = false;
        bool logged_first_success = false;
        bool demo_published = false;
        ULONGLONG defer_deadline = 0;
        ULONGLONG input_wake_cooldown_until = 0;
        int input_wake_miss_streak = 0;

        for (;;) {
            // 1. 系统待机或显示器已关闭：彻底暂停（0 唤醒、0 USB 流量）。
            if (suspended_.load(std::memory_order_acquire) ||
                display_off_.load(std::memory_order_acquire)) {
                g_any_sleeping.store(false, std::memory_order_relaxed);
                WaitInfiniteOrWake(timer);
                continue;
            }

            // 2. 拉取控制标志与设置。
            Settings settings;
            bool need_enum = false;
            bool force_full = false;
            bool force_poll = false;
            bool manual_refresh = false;
            bool input_wake = false;
            ULONGLONG pnp_until = 0;
            ULONGLONG resume_until = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                settings = settings_;
                need_enum = candidates_dirty_ || !has_ever_enumerated;
                force_full = force_full_probe_;
                force_poll = force_poll_;
                manual_refresh = manual_refresh_;
                input_wake = input_wake_;
                pnp_until = pnp_debounce_until_;
                resume_until = resume_until_;
            }

            const ULONGLONG now = GetTickCount64();

            // 3. PnP 插拔防抖与休眠唤醒等待（让 USB 复合接收器完成全部接口挂载；手动刷新不等待）。
            const ULONGLONG hold_until = (std::max)(pnp_until, resume_until);
            if (!manual_refresh && hold_until > now) {
                WaitCoalesced(timer, hold_until - now, 100);
                continue;
            }

            // 4. 演示模式：只需发布一次静态快照，随后无限等待直到设置变更（0 唤醒）。
            if (settings.demo) {
                if (cancel_event_) ResetEvent(cancel_event_);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    force_poll_ = false;
                    force_full_probe_ = false;
                    manual_refresh_ = false;
                    input_wake_ = false;
                }
                g_any_sleeping.store(false, std::memory_order_relaxed);
                if (!demo_published || force_poll) {
                    Snapshot snap = DemoSnapshot();
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        snapshot_ = snap;
                    }
                    Publish(snap);
                    demo_published = true;
                }
                WaitInfiniteOrWake(timer);
                continue;
            }
            demo_published = false;

            // 5. 宿主不可见检测：首轮扫描完成后，若连续 90 秒没有任何显示项或设置窗读取数据，
            //    说明用户未勾选任何显示项，进入 0 唤醒挂起态，勾选瞬间由 MarkUiActive 唤醒。
            if (has_ever_enumerated && !force_poll && !force_full &&
                (now - g_last_ui_access_tick.load(std::memory_order_relaxed) > kUiIdleSuspendMs)) {
                g_any_sleeping.store(false, std::memory_order_relaxed);
                g_ui_paused.store(true, std::memory_order_release);
                // 二次检查避免与 MarkUiActive 竞态丢失唤醒。
                if (GetTickCount64() - g_last_ui_access_tick.load(std::memory_order_acquire) >
                    kUiIdleSuspendMs) {
                    WaitInfiniteOrWake(timer);
                    continue;
                }
                g_ui_paused.store(false, std::memory_order_relaxed);
            }

            // 6. 锁屏 / 屏保期间跳过 USB 轮询。
            if (!force_poll && IsWorkstationLockedOrScreenSaver()) {
                locked_paused_.store(true, std::memory_order_relaxed);
                g_any_sleeping.store(false, std::memory_order_relaxed);
                WaitCoalesced(timer, 60000ULL, 2000);
                continue;
            }
            locked_paused_.store(false, std::memory_order_relaxed);

            // 7. 清除本轮控制标志与中断事件。
            if (cancel_event_) ResetEvent(cancel_event_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_dirty_ = false;
                force_full_probe_ = false;
                force_poll_ = false;
                manual_refresh_ = false;
                input_wake_ = false;
                pnp_debounce_until_ = 0;
                resume_until_ = 0;
            }

            const unsigned clamped_secs =
                (std::min)((std::max)(settings.refresh_secs, 5u), 3600u);
            ULONGLONG effective_interval_ms = static_cast<ULONGLONG>(clamped_secs) * 1000ULL;

            // 全屏 3D 游戏自动降频，避免高负载下打扰 USB 控制器与鼠标回报率。
            if (!force_full && IsFullscreenGameActive() &&
                effective_interval_ms < kFullscreenMinIntervalMs) {
                effective_interval_ms = kFullscreenMinIntervalMs;
            }

            // 8. 按需枚举 HID 接口（首次启动、PnP 插拔、extra 配置变更或手动刷新）。
            if (need_enum) {
                cached_candidates = hid::FindCandidates(settings.extra);
                has_ever_enumerated = true;

                // 清理已拔出接收器的旧状态与缓存读数。
                std::set<GroupKey> present;
                for (const auto& c : cached_candidates) present.insert({c.vid, c.pid});
                for (auto it = groups.begin(); it != groups.end();) {
                    if (!present.count(it->first)) {
                        it = groups.erase(it);
                    } else {
                        ++it;
                    }
                }
                // 新发现的分组立即到期。
                for (const auto& k : present) {
                    if (!groups.count(k)) groups[k].next_due_tick = 0;
                }
            }

            // 若没有发现任何接收器：发布占位状态并低频等待（插入接收器时 PnP 会立即唤醒）。
            if (cached_candidates.empty()) {
                g_any_sleeping.store(false, std::memory_order_relaxed);
                Snapshot empty = BuildSnapshot(cached_candidates, groups, {}, false, now);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_ = empty;
                }
                Publish(empty);
                // PnP 正常注册时无需频繁重扫 SetupAPI，仅保留 5 分钟兜底。
                const ULONGLONG empty_wait =
                    pnp_registered_ ? (std::max)(effective_interval_ms, 300000ULL)
                                    : effective_interval_ms;
                WaitCoalesced(timer, empty_wait, 2000);
                continue;
            }

            // 9. 用户恢复输入唤醒：给无线接收器留 300ms 恢复链路，并将休眠分组提前到期。
            bool triggered_by_input = false;
            if (input_wake && !force_poll && !force_full) {
                if (now >= input_wake_cooldown_until) {
                    bool any_sleep_group = false;
                    for (auto& kv : groups) {
                        if (kv.second.sleeping_waiting_input) {
                            kv.second.next_due_tick = 0;
                            any_sleep_group = true;
                        }
                    }
                    if (any_sleep_group) {
                        triggered_by_input = true;
                        WaitCoalesced(timer, 300ULL, 50);
                        if (cancel_event_ &&
                            WaitForSingleObject(cancel_event_, 0) == WAIT_OBJECT_0) {
                            continue;
                        }
                    }
                }
            }

            const ULONGLONG poll_now = GetTickCount64();

            // 10. 高回报率鼠标活跃避让：非手动刷新且有在线设备到期时，若键鼠刚刚在 1 秒内移动，
            //     延后到短暂操作间隙再发 EP0 控制帧（带最大延后上限，保证持续操作也能更新）。
            if (!force_full && !force_poll && !triggered_by_input && logged_first_success) {
                bool any_online_due = false;
                for (const auto& kv : groups) {
                    if (kv.second.consecutive_failures == 0 && poll_now >= kv.second.next_due_tick) {
                        any_online_due = true;
                        break;
                    }
                }
                if (any_online_due) {
                    DWORD last_in = 0;
                    DWORD idle_ms = 0;
                    if (QueryLastInput(last_in, idle_ms) && idle_ms < kActiveMotionIdleMs) {
                        if (defer_deadline == 0) {
                            const ULONGLONG max_defer =
                                (std::min)(effective_interval_ms / 2ULL, 15000ULL);
                            defer_deadline = poll_now + (std::max)(max_defer, 2000ULL);
                        }
                        if (poll_now < defer_deadline) {
                            WaitCoalesced(timer, 1200ULL, 200);
                            continue;
                        }
                    }
                }
            }
            defer_deadline = 0;

            // 11. 按 (vid, pid) 分组执行实际 HID 轮询。
            const bool collect_diag = !logged_first_success;
            std::vector<std::wstring> notes;
            bool aborted_by_cancel = false;
            bool any_woken_from_sleep = false;
            bool any_polled_group = false;

            std::map<GroupKey, std::vector<const hid::Candidate*>> by_group;
            std::vector<GroupKey> group_order;
            for (const auto& c : cached_candidates) {
                const GroupKey key{c.vid, c.pid};
                if (!by_group.count(key)) group_order.push_back(key);
                by_group[key].push_back(&c);
            }

            for (const auto& key : group_order) {
                if (cancel_event_ && WaitForSingleObject(cancel_event_, 0) == WAIT_OBJECT_0) {
                    aborted_by_cancel = true;
                    break;
                }

                GroupRuntime& rt = groups[key];
                const bool due = force_poll || force_full || (poll_now >= rt.next_due_tick);
                if (!due) continue;
                any_polled_group = true;

                const auto& list = by_group[key];
                const bool use_fast_path = !force_full && !rt.good_path.empty();

                const hid::Candidate* winning = nullptr;
                hid::Reading reading{};
                hid::ReadStatus final_status = hid::ReadStatus::NoResponse;

                hid::ReadOptions opts;
                opts.fast_path = use_fast_path;
                opts.collect_diag = collect_diag;
                opts.io_event = io_event;
                opts.cancel_event = cancel_event_;

                if (use_fast_path) {
                    const hid::Candidate* target = nullptr;
                    for (const auto* c : list) {
                        if (c->path == rt.good_path) {
                            target = c;
                            break;
                        }
                    }
                    if (target) {
                        std::wstring err;
                        final_status = hid::ReadBattery(*target, reading, err, opts);
                        if (final_status == hid::ReadStatus::Ok) {
                            winning = target;
                        } else if (collect_diag && !err.empty()) {
                            notes.push_back(L"--  " + target->Label() + L" → " + err);
                        }
                    } else {
                        final_status = hid::ReadStatus::DeviceGone;
                    }
                } else {
                    for (const auto* c : list) {
                        if (cancel_event_ &&
                            WaitForSingleObject(cancel_event_, 0) == WAIT_OBJECT_0) {
                            aborted_by_cancel = true;
                            break;
                        }
                        std::wstring err;
                        const hid::ReadStatus st = hid::ReadBattery(*c, reading, err, opts);
                        if (st == hid::ReadStatus::Ok) {
                            winning = c;
                            final_status = hid::ReadStatus::Ok;
                            break;
                        }
                        if (collect_diag && !err.empty()) {
                            notes.push_back(L"--  " + c->Label() + L" → " + err);
                        }
                        if (st == hid::ReadStatus::DeviceGone) {
                            final_status = hid::ReadStatus::DeviceGone;
                        } else if (st == hid::ReadStatus::AccessDenied &&
                                   final_status != hid::ReadStatus::DeviceGone) {
                            final_status = hid::ReadStatus::AccessDenied;
                        }
                    }
                }

                if (aborted_by_cancel ||
                    (cancel_event_ && WaitForSingleObject(cancel_event_, 0) == WAIT_OBJECT_0)) {
                    aborted_by_cancel = true;
                    break;
                }

                const ULONGLONG done_now = GetTickCount64();
                if (winning && final_status == hid::ReadStatus::Ok) {
                    if (rt.sleeping_waiting_input) any_woken_from_sleep = true;
                    rt.good_path = winning->path;
                    rt.consecutive_failures = 0;
                    rt.sleeping_waiting_input = false;
                    rt.next_due_tick = done_now + effective_interval_ms;

                    DeviceState dev;
                    DisplayFor(*winning, dev.name, dev.kind);
                    dev.battery = reading.battery;
                    // 状态值约定：2 = 放电，4 = 满电，3 = 充电中。
                    dev.charging =
                        reading.charging != 0 && reading.charging != 2 && reading.charging != 4;
                    dev.connected = true;

                    rt.last_good = std::move(dev);
                    rt.has_last_good = true;
                    rt.last_good_tick = done_now;
                    GetLocalTime(&rt.last_good_time);

                    if (collect_diag) {
                        notes.push_back(Format(L"OK  %s → %d%%（充电=%d）",
                                               winning->Label().c_str(), reading.battery,
                                               reading.charging));
                    }
                } else if (final_status == hid::ReadStatus::DeviceGone) {
                    rt.good_path.clear();
                    rt.has_last_good = false;
                    rt.sleeping_waiting_input = false;
                    ++rt.consecutive_failures;
                    const int shift = (std::min)(rt.consecutive_failures, 3);
                    const ULONGLONG delay =
                        (std::min)(effective_interval_ms << shift, 60000ULL);
                    rt.next_due_tick = done_now + delay;
                    std::lock_guard<std::mutex> lock(mutex_);
                    candidates_dirty_ = true;
                } else if (final_status == hid::ReadStatus::AccessDenied) {
                    rt.sleeping_waiting_input = false;
                    ++rt.consecutive_failures;
                    const int shift = (std::min)(rt.consecutive_failures, 3);
                    const ULONGLONG delay =
                        (std::min)(effective_interval_ms << shift, kMaxAccessDeniedBackoffMs);
                    rt.next_due_tick = done_now + delay;
                } else {
                    // 设备休眠或关机：保留 good_path 与 last_good，独立指数退避至上限 5 分钟。
                    ++rt.consecutive_failures;
                    const int shift = (std::min)(rt.consecutive_failures, 4);
                    const ULONGLONG delay =
                        (std::min)(effective_interval_ms << shift, kMaxBackoffMs);
                    rt.next_due_tick = done_now + delay;
                    rt.sleeping_waiting_input = true;
                }
            }

            if (aborted_by_cancel) continue;

            // 更新输入唤醒冷却，避免关机外设在用户连续打字时被反复探测。
            if (any_woken_from_sleep) {
                input_wake_miss_streak = 0;
                input_wake_cooldown_until = 0;
            } else if (triggered_by_input) {
                ++input_wake_miss_streak;
                const int shift = (std::min)(input_wake_miss_streak - 1, 4);
                const ULONGLONG cooldown = (std::min)(15000ULL << shift, kMaxBackoffMs);
                input_wake_cooldown_until = GetTickCount64() + cooldown;
            }
            g_input_wake_cooldown_until.store(input_wake_cooldown_until, std::memory_order_relaxed);

            // 同步休眠标记给 DataRequired() 做零开销用户活跃检测。
            bool any_sleeping = false;
            for (const auto& kv : groups) {
                if (kv.second.sleeping_waiting_input) {
                    any_sleeping = true;
                    break;
                }
            }
            if (any_sleeping) {
                DWORD tick = 0;
                DWORD idle = 0;
                if (QueryLastInput(tick, idle)) {
                    g_sleep_input_dwtime.store(tick, std::memory_order_relaxed);
                }
            }
            g_any_sleeping.store(any_sleeping, std::memory_order_release);

            // 12. 组装快照并按脏值发布。
            const ULONGLONG after_now = GetTickCount64();
            if (any_polled_group || need_enum) {
                Snapshot snap =
                    BuildSnapshot(cached_candidates, groups, notes, collect_diag, after_now);

                if (!logged_first_success) {
                    const bool any_online =
                        std::any_of(snap.devices.begin(), snap.devices.end(),
                                    [](const DeviceState& d) { return d.connected; });
                    if (any_online) {
                        logged_first_success = true;
                        Log(L"首次读数成功\n" + snap.note);
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_ = snap;
                }
                Publish(snap);
            }

            // 13. 计算下一台最近到期设备的精确等待时间，并用 Timer Coalescing 休眠。
            ULONGLONG next_wake = after_now + effective_interval_ms;
            for (const auto& kv : groups) {
                if (kv.second.next_due_tick > 0 && kv.second.next_due_tick < next_wake) {
                    next_wake = kv.second.next_due_tick;
                }
            }
            const ULONGLONG sleep_ms =
                (next_wake > after_now) ? (next_wake - after_now) : 1000ULL;
            const DWORD tolerable_ms = static_cast<DWORD>(
                (std::min)((std::max)(sleep_ms / 10ULL, 200ULL), 2000ULL));
            WaitCoalesced(timer, sleep_ms, tolerable_ms);
        }
    }

    std::mutex mutex_;
    Settings settings_;
    Snapshot snapshot_;
    bool started_ = false;
    bool candidates_dirty_ = true;
    bool force_full_probe_ = false;
    bool force_poll_ = false;
    bool manual_refresh_ = false;
    bool input_wake_ = false;
    ULONGLONG pnp_debounce_until_ = 0;
    ULONGLONG resume_until_ = 0;

    std::atomic<bool> suspended_{false};
    std::atomic<bool> display_off_{false};
    std::atomic<bool> locked_paused_{false};

    HANDLE wake_event_ = nullptr;
    HANDLE cancel_event_ = nullptr;
    HCMNOTIFICATION pnp_notify_ = nullptr;
    bool pnp_registered_ = false;
    HPOWERNOTIFY suspend_notify_ = nullptr;
    HPOWERNOTIFY display_notify_ = nullptr;
    HPOWERNOTIFY presence_notify_ = nullptr;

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

/// 标记宿主仍在使用插件展示数据；热路径零锁、每 5 秒最多写一次原子时间戳。
inline void MarkUiActive() {
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prev = g_last_ui_access_tick.load(std::memory_order_relaxed);
    if (now - prev >= 5000ULL) {
        g_last_ui_access_tick.store(now, std::memory_order_relaxed);
    }
    if (g_ui_paused.load(std::memory_order_relaxed)) {
        if (g_ui_paused.exchange(false, std::memory_order_acq_rel)) {
            g_poller.WakeFromUiPause();
        }
    }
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
    std::vector<const DeviceState*> valid;
    size_t online_count = 0;
    for (const auto& d : snap.devices) {
        if (d.connected || d.battery >= 0) {
            valid.push_back(&d);
            if (d.connected) ++online_count;
        }
    }
    if (valid.empty()) return L"电量岛：未发现可读数的 2.4G 外设";

    std::wstring text =
        online_count > 0 ? Format(L"电量岛 · %zu 台在线", online_count) : L"电量岛 · 休眠缓存";
    for (size_t i = 0; i < valid.size() && i < 5; ++i) {
        const DeviceState& d = *valid[i];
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
int g_last_published[kItemCount] = {-2, -2, -2, -2};
bool g_last_pub_hide = false;
bool g_last_pub_space = false;
std::wstring g_last_pub_tooltip;

void Publish(const Snapshot& snap) {
    // 采集线程和宿主的采集线程都会调，串行化，免得两个线程交错翻转双缓冲。
    std::lock_guard<std::mutex> publish_lock(g_publish_mutex);
    const bool hide = g_hide_percent.load(std::memory_order_relaxed);
    const bool space = g_space_unit.load(std::memory_order_relaxed);
    const bool fmt_changed = (hide != g_last_pub_hide) || (space != g_last_pub_space);

    const DeviceKind kinds[3] = {DeviceKind::Mouse, DeviceKind::Keyboard, DeviceKind::Headset};
    int values[kItemCount];
    for (int i = 0; i < 3; ++i) values[i] = snap.MinBattery(kinds[i]);
    values[3] = snap.MinBatteryAny();

    for (int i = 0; i < kItemCount; ++i) {
        if (values[i] != g_last_published[i] || fmt_changed) {
            g_numbers[i].store(values[i], std::memory_order_relaxed);
            g_value[i].Set(ValueText(values[i], hide, space));
            g_last_published[i] = values[i];
        }
    }
    g_last_pub_hide = hide;
    g_last_pub_space = space;

    std::wstring tip = TooltipText(snap, hide, space);
    if (tip != g_last_pub_tooltip) {
        g_tooltip.Set(tip);
        g_last_pub_tooltip = std::move(tip);
    }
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
        g_poller.InitSettings(settings);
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

    const wchar_t* GetItemValueText() const override {
        MarkUiActive();
        return g_value[index_].Get();
    }

    const wchar_t* GetItemValueSampleText() const override { return SampleText(); }

    /// 用户在任务栏窗口里打开「显示状态条」时，电量画成背后的进度条。
    int IsDrawResourceUsageGraph() const override { return 1; }

    float GetResourceUsageGraphValue() const override {
        MarkUiActive();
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

        // 仅当存在休眠外设且已过冷却期时，搭宿主的 1Hz 顺风车检查键鼠输入变化（~100ns，零额外唤醒）。
        if (g_any_sleeping.load(std::memory_order_acquire) &&
            GetTickCount64() >= g_input_wake_cooldown_until.load(std::memory_order_relaxed)) {
            DWORD tick = 0;
            DWORD idle = 0;
            if (QueryLastInput(tick, idle) &&
                tick != g_sleep_input_dwtime.load(std::memory_order_relaxed)) {
                if (g_any_sleeping.exchange(false, std::memory_order_acq_rel)) {
                    g_poller.NotifyUserInput();
                }
            }
        }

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

    const wchar_t* GetTooltipInfo() override {
        MarkUiActive();
        return g_tooltip.Get();
    }

    void OnInitialize(ITrafficMonitor* app) override {
        (void)app;
        // 延迟到 OnExtenedInfo(EI_CONFIG_DIR) 拿到磁盘配置后再启动轮询，
        // 避免启动瞬间按默认参数和磁盘参数各做一次全量 HID 扫描。
        Log(L"已被 TrafficMonitor 加载");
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
            // 优先直接用磁盘设置启动；若旧版宿主先前已调过 DataRequired 启动了线程，则同步新设置。
            StartPolling();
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
        MarkUiActive();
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
    MarkUiActive();
    Snapshot snap;
    if (!g_poller.Get(snap)) return L"正在读取设备…";

    std::wstring text;
    for (const auto& d : snap.devices) {
        if (!d.connected && d.battery < 0) continue;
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
