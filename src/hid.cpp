#include "hid.h"

#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <hidclass.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace hid {
namespace {

constexpr uint8_t kReportShort = 0x11;        // 短命令报告的 Report ID
constexpr uint8_t kCmdDeviceStatus = 0x06;    // 读取身份 / 电量的命令字
constexpr size_t kFeatureLenNative = 65;      // 实机描述符给出的长度（含 Report ID）
constexpr size_t kFeatureLenCompat = 21;      // 兼容长度：20 字节载荷 + Report ID

constexpr uint16_t kAulaVid = 0x05AC;
constexpr uint16_t kAulaPid = 0x024F;
constexpr uint16_t kAulaUsagePage = 0xFF60;
constexpr size_t kAulaReportLen = 33;
constexpr uint8_t kAulaCmd0 = 0x20;
constexpr uint8_t kAulaCmd1 = 0x01;

constexpr DWORD kFeatureIoctlTimeoutMs = 500;
constexpr DWORD kFlushIoctlTimeoutMs = 100;

bool IsKnownVendor(uint16_t vid) { return vid == 0x5253 || vid == 0x3837; }

bool IsVendorPage(uint16_t page) { return page == 0xFF01 || page == 0xFF0B; }

bool IsL7FamilyPid(uint16_t pid) {
    switch (pid) {
        case 0x00B0:
        case 0x1020:
        case 0x1021:
        case 0x1019:
        case 0x1024:
            return true;
        default:
            return false;
    }
}

bool IsTargetVidPid(uint16_t vid, uint16_t pid, const std::vector<ExtraDevice>& extra) {
    if (vid == kAulaVid && pid == kAulaPid) return true;
    if (IsKnownVendor(vid)) return true;
    for (const auto& e : extra) {
        if (e.vid == vid && (e.pid == pid || e.pid == 0)) return true;
    }
    return false;
}

bool IsDisconnectError(DWORD code) {
    switch (code) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_DEVICE_NOT_CONNECTED:
        case ERROR_NO_SUCH_DEVICE:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_BAD_UNIT:
        case ERROR_INVALID_HANDLE:
            return true;
        default:
            return false;
    }
}

std::wstring Win32ErrorFromCode(DWORD code) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring text = buf ? buf : L"";
    if (buf) LocalFree(buf);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' '))
        text.pop_back();
    return text + L"（错误码 " + std::to_wstring(code) + L"）";
}

std::wstring Win32Error() { return Win32ErrorFromCode(GetLastError()); }

std::wstring Hex(const unsigned char* data, size_t len) {
    static const wchar_t* kDigits = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(len * 3);
    for (size_t i = 0; i < len; ++i) {
        if (i) out.push_back(L' ');
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0F]);
    }
    return out;
}

int HexDigit(wchar_t ch) {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
    if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
    return -1;
}

bool MatchAsciiCI(const std::wstring& s, size_t pos, const wchar_t* lit, size_t len) {
    if (pos + len > s.size()) return false;
    for (size_t i = 0; i < len; ++i) {
        wchar_t c = s[pos + i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != lit[i]) return false;
    }
    return true;
}

/// 从设备接口路径预解析 VID / PID（不打开设备、不触发任何 USB 通信）。
/// 支持标准 USB HID（`vid_XXXX&pid_YYYY`）与 BLE HID（`vid&02XXXX_pid&YYYY`）。
bool ParsePathVidPid(const std::wstring& path, uint16_t& vid, uint16_t& pid) {
    bool got_vid = false;
    bool got_pid = false;
    for (size_t i = 0; i + 8 <= path.size(); ++i) {
        if (!got_vid && (MatchAsciiCI(path, i, L"vid_", 4) || MatchAsciiCI(path, i, L"vid&", 4))) {
            size_t j = i + 4;
            uint32_t val = 0;
            int digits = 0;
            while (j < path.size() && digits < 8) {
                const int d = HexDigit(path[j]);
                if (d < 0) break;
                val = (val << 4) | static_cast<uint32_t>(d);
                ++digits;
                ++j;
            }
            if (digits >= 4) {
                vid = static_cast<uint16_t>(val & 0xFFFF);
                got_vid = true;
            }
        } else if (!got_pid &&
                   (MatchAsciiCI(path, i, L"pid_", 4) || MatchAsciiCI(path, i, L"pid&", 4))) {
            size_t j = i + 4;
            uint32_t val = 0;
            int digits = 0;
            while (j < path.size() && digits < 8) {
                const int d = HexDigit(path[j]);
                if (d < 0) break;
                val = (val << 4) | static_cast<uint32_t>(d);
                ++digits;
                ++j;
            }
            if (digits >= 4) {
                pid = static_cast<uint16_t>(val & 0xFFFF);
                got_pid = true;
            }
        }
        if (got_vid && got_pid) return true;
    }
    return false;
}

/// 路径里的 `&mi_0X` 就是 USB 接口号（AULA 接收器要用它区分 3 / 4 号集合），大小写无关。
int ParseInterfaceNumber(const std::wstring& path) {
    for (size_t pos = 0; pos + 6 <= path.size(); ++pos) {
        if (!MatchAsciiCI(path, pos, L"&mi_", 4)) continue;
        const int hi = HexDigit(path[pos + 4]);
        const int lo = HexDigit(path[pos + 5]);
        if (hi < 0 || lo < 0) return 0;
        return hi * 16 + lo;
    }
    return 0;
}

/// 若调用方未提供可复用事件，则在当前作用域临时创建并在析构时释放。
struct ScopedEvent {
    HANDLE handle = nullptr;
    bool owned = false;

    explicit ScopedEvent(void* external) {
        if (external) {
            handle = static_cast<HANDLE>(external);
            owned = false;
        } else {
            handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            owned = handle != nullptr;
        }
    }

    ~ScopedEvent() {
        if (owned && handle) CloseHandle(handle);
    }

    ScopedEvent(const ScopedEvent&) = delete;
    ScopedEvent& operator=(const ScopedEvent&) = delete;
};

bool InterruptibleSleep(HANDLE cancel_event, DWORD ms) {
    if (ms == 0) return true;
    if (!cancel_event) {
        Sleep(ms);
        return true;
    }
    return WaitForSingleObject(cancel_event, ms) == WAIT_TIMEOUT;
}

bool WaitOverlappedIo(HANDLE dev, OVERLAPPED& ov, DWORD timeout_ms, HANDLE cancel_event,
                      DWORD& transferred, DWORD& last_err, bool& cancelled) {
    cancelled = false;
    HANDLE handles[2] = {ov.hEvent, cancel_event};
    const DWORD count = cancel_event ? 2u : 1u;
    const DWORD wait = WaitForMultipleObjects(count, handles, FALSE, timeout_ms);
    if (wait == WAIT_OBJECT_0) {
        if (GetOverlappedResult(dev, &ov, &transferred, FALSE)) {
            last_err = ERROR_SUCCESS;
            return true;
        }
        last_err = GetLastError();
        return false;
    }

    cancelled = (wait == WAIT_OBJECT_0 + 1);
    const DWORD abort_err = cancelled ? ERROR_OPERATION_ABORTED : ERROR_TIMEOUT;
    CancelIoEx(dev, &ov);
    // 必须等驱动真正结束已取消的 IRP，防止返回后覆写已释放的栈上 OVERLAPPED/缓冲区。
    if (WaitForSingleObject(ov.hEvent, 500) == WAIT_OBJECT_0) {
        if (!cancelled && GetOverlappedResult(dev, &ov, &transferred, FALSE)) {
            last_err = ERROR_SUCCESS;
            return true;
        }
    }
    last_err = abort_err;
    return false;
}

bool IoctlTimeout(HANDLE dev, DWORD code, void* in_buf, DWORD in_len, void* out_buf, DWORD out_len,
                  DWORD timeout_ms, HANDLE io_event, HANDLE cancel_event, DWORD& last_err,
                  bool& cancelled) {
    cancelled = false;
    last_err = ERROR_SUCCESS;
    if (!io_event) {
        last_err = ERROR_INVALID_HANDLE;
        return false;
    }
    ResetEvent(io_event);
    OVERLAPPED ov{};
    ov.hEvent = io_event;

    DWORD bytes = 0;
    const BOOL ok = DeviceIoControl(dev, code, in_buf, in_len, out_buf, out_len, &bytes, &ov);
    if (ok) return true;
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        last_err = err;
        return false;
    }
    return WaitOverlappedIo(dev, ov, timeout_ms, cancel_event, bytes, last_err, cancelled);
}

int ReadTimeout(HANDLE dev, unsigned char* buf, DWORD len, DWORD timeout_ms, HANDLE io_event,
                HANDLE cancel_event, DWORD& last_err, bool& cancelled) {
    cancelled = false;
    last_err = ERROR_SUCCESS;
    if (!io_event) {
        last_err = ERROR_INVALID_HANDLE;
        return 0;
    }
    ResetEvent(io_event);
    OVERLAPPED ov{};
    ov.hEvent = io_event;

    DWORD read = 0;
    const BOOL ok = ReadFile(dev, buf, len, &read, &ov);
    if (ok) return static_cast<int>(read);
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        last_err = err;
        return 0;
    }
    if (WaitOverlappedIo(dev, ov, timeout_ms, cancel_event, read, last_err, cancelled)) {
        return static_cast<int>(read);
    }
    return 0;
}

bool WriteTimeout(HANDLE dev, const unsigned char* buf, DWORD len, DWORD timeout_ms,
                  HANDLE io_event, HANDLE cancel_event, DWORD& last_err, bool& cancelled) {
    cancelled = false;
    last_err = ERROR_SUCCESS;
    if (!io_event) {
        last_err = ERROR_INVALID_HANDLE;
        return false;
    }
    ResetEvent(io_event);
    OVERLAPPED ov{};
    ov.hEvent = io_event;

    DWORD written = 0;
    const BOOL ok = WriteFile(dev, buf, len, &written, &ov);
    if (ok) return true;
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        last_err = err;
        return false;
    }
    return WaitOverlappedIo(dev, ov, timeout_ms, cancel_event, written, last_err, cancelled);
}

HANDLE OpenDevice(const std::wstring& path, bool overlapped) {
    const DWORD flags = overlapped ? FILE_FLAG_OVERLAPPED : 0;
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, flags,
                       nullptr);
}

/// 解析迈从载荷（前 11 字节有效）。
bool ParsePayload(const unsigned char* d, size_t len, Reading& out) {
    if (len < 11) return false;
    out.vid = static_cast<uint16_t>(d[0] | (d[1] << 8));
    out.pid = static_cast<uint16_t>(d[2] | (d[3] << 8));
    out.firmware = static_cast<uint32_t>(d[4]) | (static_cast<uint32_t>(d[5]) << 8) |
                   (static_cast<uint32_t>(d[6]) << 16) | (static_cast<uint32_t>(d[7]) << 24);
    out.flags = d[8];
    out.battery = d[9];
    out.charging = d[10];
    return true;
}

/// 解析狼蛛应答帧。帧头可能带 Report ID，所以两种起点都接受。
bool ParseAula(const unsigned char* d, int n, int& battery) {
    int pos;
    if (n >= 4 && d[0] == kAulaCmd0 && d[1] == kAulaCmd1) {
        pos = 0;
    } else if (n >= 5 && d[1] == kAulaCmd0 && d[2] == kAulaCmd1) {
        pos = 1;
    } else {
        return false;
    }
    if (pos + 3 >= n) return false;
    const int value = d[pos + 3];
    if (value > 100) return false;
    // 末字节是前面所有字节之和；帧长不足时跳过校验（不同接口长度不同）。
    if (pos == 0 && n >= static_cast<int>(kAulaReportLen)) {
        unsigned char sum = 0;
        for (int i = 0; i < n - 1; ++i) sum = static_cast<unsigned char>(sum + d[i]);
        if (sum != d[n - 1]) return false;
    }
    battery = value;
    return true;
}

/// 报文组合（是否取反 + 帧长）。不同固件不一样，设备插着不动时基本恒定，
/// 记住上一次成功的那组就能少做十几次无用往返。
struct Combo {
    bool inverted;
    size_t len;
};

std::mutex g_combo_mutex;
std::map<uint32_t, Combo> g_combo_cache;  // key = vid << 16 | pid

ReadStatus TryFeatureRead(HANDLE dev, uint8_t rid, bool inverted, size_t len, HANDLE io_event,
                          HANDLE cancel_event, bool collect_diag, Reading& out, std::wstring& err,
                          int attempts) {
    if (len < 13 || len > kFeatureLenNative) return ReadStatus::IoError;

    unsigned char req[kFeatureLenNative];
    const unsigned char inv = inverted ? 0xFF : 0x00;
    std::memset(req, inv, len);
    req[0] = rid;
    req[1] = static_cast<unsigned char>(kCmdDeviceStatus ^ inv);

    unsigned char rsp[kFeatureLenNative];
    unsigned char payload[kFeatureLenNative];
    std::wstring last_raw;

    for (int attempt = 0; attempt < attempts; ++attempt) {
        DWORD io_err = ERROR_SUCCESS;
        bool cancelled = false;
        if (!IoctlTimeout(dev, IOCTL_HID_SET_FEATURE, req, static_cast<DWORD>(len), nullptr, 0,
                          kFeatureIoctlTimeoutMs, io_event, cancel_event, io_err, cancelled)) {
            if (cancelled) return ReadStatus::IoError;
            if (collect_diag) err = L"发送 0x11/0x06 失败：" + Win32ErrorFromCode(io_err);
            return IsDisconnectError(io_err) ? ReadStatus::DeviceGone : ReadStatus::IoError;
        }

        if (!InterruptibleSleep(cancel_event, 25)) return ReadStatus::IoError;

        std::memset(rsp, 0, len);
        rsp[0] = rid;
        if (!IoctlTimeout(dev, IOCTL_HID_GET_FEATURE, nullptr, 0, rsp, static_cast<DWORD>(len),
                          kFeatureIoctlTimeoutMs, io_event, cancel_event, io_err, cancelled)) {
            if (cancelled) return ReadStatus::IoError;
            if (collect_diag) err = L"读取 Feature Report 失败：" + Win32ErrorFromCode(io_err);
            return IsDisconnectError(io_err) ? ReadStatus::DeviceGone : ReadStatus::IoError;
        }

        if (collect_diag) {
            last_raw = Hex(rsp, (std::min)(len, static_cast<size_t>(24)));
        }

        // 设备不响应时会把刚写进去的帧原样回显，必须排除这种「假成功」。
        const bool echoed = std::memcmp(rsp, req, len) == 0;
        const bool echo_ok = ((rsp[1] ^ inv) == kCmdDeviceStatus);
        bool any_nonzero = false;
        for (size_t i = 2; i < len; ++i) {
            if (rsp[i] != 0) {
                any_nonzero = true;
                break;
            }
        }

        if (echo_ok && !echoed && any_nonzero) {
            const size_t payload_len = len - 2;
            for (size_t i = 0; i < payload_len; ++i) payload[i] = rsp[i + 2] ^ inv;
            if (ParsePayload(payload, payload_len, out) && out.vid != 0 && out.battery <= 100) {
                out.inverted = inverted;
                out.frame_len = len;
                if (collect_diag) out.raw = last_raw;
                return ReadStatus::Ok;
            }
        }

        // 最后一次失败后不再空等。
        if (attempt + 1 < attempts) {
            if (!InterruptibleSleep(cancel_event, static_cast<DWORD>(25 + 30 * attempt))) {
                return ReadStatus::IoError;
            }
        }
    }

    if (collect_diag) {
        err = L"0x" + std::to_wstring(rid) + L" 帧长 " + std::to_wstring(len) +
              (inverted ? L" 取反" : L" 原样") + L"：" + std::to_wstring(attempts) +
              L" 次重试后无有效响应（最后一帧 " + last_raw + L"）";
    }
    return ReadStatus::NoResponse;
}

ReadStatus ReadFeature(HANDLE dev, const Candidate& c, HANDLE io_event, HANDLE cancel_event,
                       const ReadOptions& opts, Reading& out, std::wstring& err) {
    // 实机 L7 Pro 走 65 字节取反帧；部分固件是 21 字节 / 不取反。
    const Combo combos[] = {{true, kFeatureLenNative},
                            {true, kFeatureLenCompat},
                            {false, kFeatureLenNative},
                            {false, kFeatureLenCompat}};

    const uint32_t key = (static_cast<uint32_t>(c.vid) << 16) | c.pid;
    Combo cached{};
    bool has_cached = false;
    {
        std::lock_guard<std::mutex> lock(g_combo_mutex);
        const auto it = g_combo_cache.find(key);
        if (it != g_combo_cache.end()) {
            cached = it->second;
            has_cached = true;
        }
    }

    // 已知可用路径的快速通道：只试已验证的那一组 Combo，最多 2 次尝试（约 25~90ms）。
    if (opts.fast_path) {
        const Combo target = has_cached ? cached : combos[0];
        const ReadStatus st = TryFeatureRead(dev, kReportShort, target.inverted, target.len,
                                             io_event, cancel_event, opts.collect_diag, out, err, 2);
        if (st == ReadStatus::Ok) {
            if (!has_cached) {
                std::lock_guard<std::mutex> lock(g_combo_mutex);
                g_combo_cache[key] = target;
            }
            if (opts.collect_diag) out.label = c.Label() + L" | RAW " + out.raw;
        }
        return st;
    }

    Combo order[4];
    size_t order_count = 0;
    if (has_cached) order[order_count++] = cached;
    for (const auto& combo : combos) {
        if (has_cached && combo.inverted == cached.inverted && combo.len == cached.len) continue;
        order[order_count++] = combo;
    }

    std::wstring errors;
    ReadStatus last_status = ReadStatus::NoResponse;
    for (size_t i = 0; i < order_count; ++i) {
        if (cancel_event && WaitForSingleObject(cancel_event, 0) == WAIT_OBJECT_0) {
            return ReadStatus::IoError;
        }
        std::wstring one;
        const int attempts = (i == 0) ? 6 : 2;
        const ReadStatus st =
            TryFeatureRead(dev, kReportShort, order[i].inverted, order[i].len, io_event,
                           cancel_event, opts.collect_diag, out, one, attempts);
        if (st == ReadStatus::Ok) {
            {
                std::lock_guard<std::mutex> lock(g_combo_mutex);
                g_combo_cache[key] = order[i];
            }
            if (opts.collect_diag) out.label = c.Label() + L" | RAW " + out.raw;
            return ReadStatus::Ok;
        }
        if (st == ReadStatus::DeviceGone) {
            if (opts.collect_diag) err = one;
            return ReadStatus::DeviceGone;
        }
        last_status = st;
        if (opts.collect_diag && !one.empty()) {
            if (!errors.empty()) errors += L"；";
            errors += one;
        }
    }
    if (opts.collect_diag) err = errors;
    return last_status;
}

ReadStatus ReadAula(HANDLE dev, const Candidate& c, HANDLE io_event, HANDLE cancel_event,
                    const ReadOptions& opts, Reading& out, std::wstring& err) {
    // [Report ID 0x00][20 01][00] 其余填充
    unsigned char frame[kAulaReportLen] = {};
    frame[1] = kAulaCmd0;
    frame[2] = kAulaCmd1;

    const int attempts = opts.fast_path ? 2 : 4;
    const DWORD read_budget_ms = opts.fast_path ? 380 : 600;
    std::wstring last_raw;

    for (int attempt = 0; attempt < attempts; ++attempt) {
        DWORD io_err = ERROR_SUCCESS;
        bool cancelled = false;

        // 用 IOCTL_HID_FLUSH_QUEUE 零等待清空内核积压的旧上报，替代每次 10ms 的超时空读。
        IoctlTimeout(dev, IOCTL_HID_FLUSH_QUEUE, nullptr, 0, nullptr, 0, kFlushIoctlTimeoutMs,
                     io_event, cancel_event, io_err, cancelled);
        if (cancelled) return ReadStatus::IoError;

        if (!WriteTimeout(dev, frame, static_cast<DWORD>(sizeof(frame)), 350, io_event,
                          cancel_event, io_err, cancelled)) {
            if (cancelled) return ReadStatus::IoError;
            if (opts.collect_diag) err = L"发送电量查询失败：" + Win32ErrorFromCode(io_err);
            return IsDisconnectError(io_err) ? ReadStatus::DeviceGone : ReadStatus::IoError;
        }

        // 不再固定 Sleep(30)：直接进入异步读预算窗口，设备 2~5ms 回包即可立刻返回，
        // 同时可跳过同一接口上夹杂的无关上报帧。
        const ULONGLONG deadline = GetTickCount64() + read_budget_ms;
        for (int pkt = 0; pkt < 16; ++pkt) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) break;
            const DWORD remain = static_cast<DWORD>(deadline - now);

            unsigned char buf[64] = {};
            const int n = ReadTimeout(dev, buf, static_cast<DWORD>(kAulaReportLen), remain,
                                      io_event, cancel_event, io_err, cancelled);
            if (cancelled) return ReadStatus::IoError;
            if (n <= 0) {
                if (IsDisconnectError(io_err)) {
                    if (opts.collect_diag) err = L"读取中断报告失败：" + Win32ErrorFromCode(io_err);
                    return ReadStatus::DeviceGone;
                }
                break;  // 本轮超时，退出读循环
            }
            if (n >= 4) {
                if (opts.collect_diag) last_raw = Hex(buf, (std::min)(n, 16));
                int battery = 0;
                if (ParseAula(buf, n, battery)) {
                    out.vid = c.vid;
                    out.pid = c.pid;
                    out.firmware = 0;
                    out.flags = 0;
                    out.battery = battery;
                    out.charging = 0;  // 该协议只回电量，没有充电位
                    out.inverted = false;
                    out.frame_len = kAulaReportLen;
                    if (opts.collect_diag) {
                        out.raw = last_raw;
                        out.label = c.Label() + L" | RAW " + last_raw;
                    }
                    return ReadStatus::Ok;
                }
            }
        }

        if (attempt + 1 < attempts) {
            if (!InterruptibleSleep(cancel_event, static_cast<DWORD>(40 + 40 * attempt))) {
                return ReadStatus::IoError;
            }
        }
    }

    if (opts.collect_diag) {
        err = L"狼蛛查询 " + std::to_wstring(attempts) + L" 次后仍无有效应答（最后一帧：" +
              last_raw + L"）";
    }
    return ReadStatus::NoResponse;
}

}  // namespace

std::wstring Candidate::Label() const {
    wchar_t buf[512];
    swprintf_s(buf, L"%04X:%04X  page=0x%04X usage=0x%04X if=%d  %s", vid, pid, usage_page, usage,
               iface, product.c_str());
    return buf;
}

std::vector<Candidate> FindCandidates(const std::vector<ExtraDevice>& extra) {
    std::vector<Candidate> out;

    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO set =
        SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return out;

    SP_DEVICE_INTERFACE_DATA interface_data{};
    interface_data.cbSize = sizeof(interface_data);
    std::vector<unsigned char> buffer;

    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &interface_data); ++i) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &interface_data, nullptr, 0, &needed, nullptr);
        if (needed == 0) continue;

        if (buffer.size() < needed) buffer.resize(needed);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buffer.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &interface_data, detail, needed, nullptr,
                                              nullptr))
            continue;

        std::wstring path = detail->DevicePath;

        // 预过滤：在打开任何句柄前先从设备路径解析 VID/PID，彻底避开系统里其余几十个
        // 无关 HID 设备（触控板、耳机、RGB、ACPI 等），避免触发 CreateFileW 与 USB 描述符查询。
        uint16_t path_vid = 0;
        uint16_t path_pid = 0;
        if (!ParsePathVidPid(path, path_vid, path_pid)) continue;
        if (!IsTargetVidPid(path_vid, path_pid, extra)) continue;

        // 枚举阶段只需只读元数据访问（dwDesiredAccess = 0），轻量且不触发读写 IRP。
        HANDLE dev = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
        if (dev == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attrs{};
        attrs.Size = sizeof(attrs);
        if (!HidD_GetAttributes(dev, &attrs)) {
            CloseHandle(dev);
            continue;
        }

        uint16_t usage_page = 0;
        uint16_t usage = 0;
        USHORT feature_len = 0;
        USHORT output_len = 0;
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        if (HidD_GetPreparsedData(dev, &preparsed) && preparsed) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS) {
                usage_page = caps.UsagePage;
                usage = caps.Usage;
                feature_len = caps.FeatureReportByteLength;
                output_len = caps.OutputReportByteLength;
            }
            HidD_FreePreparsedData(preparsed);
        }

        // 标准系统独占的鼠标 / 键盘顶层集合（Generic Desktop 0x01, Mouse 0x02 / Keyboard 0x06）
        // Windows 禁止读写打开，不可能承载厂商电量协议，直接跳过。
        if (usage_page == 0x01 && (usage == 0x02 || usage == 0x06)) {
            CloseHandle(dev);
            continue;
        }

        const uint16_t vid = attrs.VendorID;
        const uint16_t pid = attrs.ProductID;

        const auto extra_match = std::find_if(
            extra.begin(), extra.end(), [&](const ExtraDevice& e) {
                return e.vid == vid && (e.pid == pid || e.pid == 0);
            });
        const bool has_extra = extra_match != extra.end();

        // ---- 狼蛛 AULA 接收器：只有中断报告，没有 Feature Report ----
        if (vid == kAulaVid && pid == kAulaPid && usage_page == kAulaUsagePage) {
            // Windows hidclass 要求 WriteFile 长度严格等于 OutputReportByteLength，
            // 4 号接口为 65B，发送 33B 必然返回 ERROR_INVALID_PARAMETER (87)，直接跳过。
            if (output_len != kAulaReportLen) {
                CloseHandle(dev);
                continue;
            }
            wchar_t product[256] = {};
            HidD_GetProductString(dev, product, sizeof(product));
            CloseHandle(dev);

            Candidate c;
            c.path = std::move(path);
            c.vid = vid;
            c.pid = pid;
            c.usage_page = usage_page;
            c.usage = usage;
            c.iface = ParseInterfaceNumber(c.path);
            c.product = product;
            c.protocol = Protocol::AulaRaw;
            c.keyboard = true;
            c.display_name = has_extra ? extra_match->name : L"狼蛛 F98 Pro";
            // 32 字节报文在 interface 3；4 号是 64 字节的另一套集合，排后面。
            c.priority = (c.iface == 3) ? 0 : 6;
            out.push_back(std::move(c));
            continue;
        }

        const bool vendor_known = IsKnownVendor(vid);
        const bool page_ok =
            IsVendorPage(usage_page) ||
            (has_extra && extra_match->has_usage_page && extra_match->usage_page == usage_page);
        const bool pid_ok = IsL7FamilyPid(pid);

        if ((!vendor_known && !has_extra) || (!page_ok && !pid_ok && !has_extra) ||
            feature_len == 0) {
            CloseHandle(dev);
            continue;
        }

        // 仅对最终命中的目标集合查一次 USB 产品字符串（结合端点缓存后，平时几乎永不调用）。
        wchar_t product[256] = {};
        HidD_GetProductString(dev, product, sizeof(product));
        CloseHandle(dev);

        // 实测：配置集合是 UsagePage 0xFF01（mi_02&col02），
        // 0xFF0B 是同一接收器的另一个集合，不响应 0x06，排在后面。
        int priority;
        if (usage_page == 0xFF01 && pid_ok) priority = 0;
        else if (page_ok && pid_ok) priority = 1;
        else if (page_ok) priority = 2;
        else if (has_extra) priority = 3;
        else priority = 4;

        Candidate c;
        c.path = std::move(path);
        c.vid = vid;
        c.pid = pid;
        c.usage_page = usage_page;
        c.usage = usage;
        c.iface = ParseInterfaceNumber(c.path);
        c.product = product;
        c.protocol = Protocol::Feature;
        c.keyboard = false;
        if (has_extra) c.display_name = extra_match->name;
        c.priority = priority;
        out.push_back(std::move(c));
    }

    SetupDiDestroyDeviceInfoList(set);

    std::stable_sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
        if (a.priority != b.priority) return a.priority < b.priority;
        if (a.vid != b.vid) return a.vid < b.vid;
        if (a.pid != b.pid) return a.pid < b.pid;
        return a.iface < b.iface;
    });
    return out;
}

ReadStatus ReadBattery(const Candidate& c, Reading& out, std::wstring& err,
                       const ReadOptions& opts) {
    HANDLE dev = OpenDevice(c.path, true);
    if (dev == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (opts.collect_diag) err = L"打开接口失败：" + Win32ErrorFromCode(code);
        if (IsDisconnectError(code)) return ReadStatus::DeviceGone;
        if (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION)
            return ReadStatus::AccessDenied;
        return ReadStatus::IoError;
    }

    ScopedEvent io_event(opts.io_event);
    HANDLE cancel_event = static_cast<HANDLE>(opts.cancel_event);
    ReadStatus status = ReadStatus::IoError;
    if (io_event.handle) {
        status = (c.protocol == Protocol::AulaRaw)
                     ? ReadAula(dev, c, io_event.handle, cancel_event, opts, out, err)
                     : ReadFeature(dev, c, io_event.handle, cancel_event, opts, out, err);
    }
    CloseHandle(dev);
    return status;
}

std::wstring Dump(const std::vector<ExtraDevice>& extra) {
    std::wstring s;
    const auto list = FindCandidates(extra);
    s += L"共找到 " + std::to_wstring(list.size()) + L" 个候选接口\n";

    ScopedEvent io_event(nullptr);

    for (const auto& c : list) {
        s += L"\n- " + c.Label() + L"\n  path: " + c.path + L"\n";

        if (c.protocol == Protocol::AulaRaw) {
            HANDLE dev = OpenDevice(c.path, true);
            if (dev == INVALID_HANDLE_VALUE) {
                s += L"  打开失败：" + Win32Error() + L"\n";
                continue;
            }
            unsigned char frame[kAulaReportLen] = {};
            frame[1] = kAulaCmd0;
            frame[2] = kAulaCmd1;
            DWORD io_err = 0;
            bool cancelled = false;
            IoctlTimeout(dev, IOCTL_HID_FLUSH_QUEUE, nullptr, 0, nullptr, 0, kFlushIoctlTimeoutMs,
                         io_event.handle, nullptr, io_err, cancelled);
            if (WriteTimeout(dev, frame, static_cast<DWORD>(sizeof(frame)), 500, io_event.handle,
                             nullptr, io_err, cancelled)) {
                unsigned char rsp[kAulaReportLen] = {};
                const int n = ReadTimeout(dev, rsp, static_cast<DWORD>(sizeof(rsp)), 600,
                                          io_event.handle, nullptr, io_err, cancelled);
                if (n >= 4) {
                    s += L"  查询帧：" + Hex(frame, 4) + L"\n";
                    s += L"  应答：" + Hex(rsp, (std::min)(n, 20)) + L"\n";
                    int battery = 0;
                    s += ParseAula(rsp, n, battery)
                             ? (L"  解析：电量=" + std::to_wstring(battery) + L"%\n")
                             : L"  解析：帧头或校验不匹配\n";
                } else {
                    s += L"  无应答\n";
                }
            } else {
                s += L"  发送失败：" + Win32ErrorFromCode(io_err) + L"\n";
            }
            CloseHandle(dev);
            continue;
        }

        HANDLE dev = OpenDevice(c.path, true);
        if (dev == INVALID_HANDLE_VALUE) {
            s += L"  打开失败：" + Win32Error() + L"\n";
            continue;
        }
        for (size_t len : {kFeatureLenNative, kFeatureLenCompat}) {
            unsigned char req[kFeatureLenNative];
            std::memset(req, 0xFF, len);
            req[0] = kReportShort;
            req[1] = static_cast<unsigned char>(kCmdDeviceStatus ^ 0xFF);
            DWORD io_err = 0;
            bool cancelled = false;
            if (!IoctlTimeout(dev, IOCTL_HID_SET_FEATURE, req, static_cast<DWORD>(len), nullptr, 0,
                              kFeatureIoctlTimeoutMs, io_event.handle, nullptr, io_err,
                              cancelled)) {
                s += L"  " + std::to_wstring(len) + L"B 发送失败：" + Win32ErrorFromCode(io_err) +
                     L"\n";
                continue;
            }
            Sleep(40);
            unsigned char rsp[kFeatureLenNative] = {};
            rsp[0] = kReportShort;
            if (!IoctlTimeout(dev, IOCTL_HID_GET_FEATURE, nullptr, 0, rsp, static_cast<DWORD>(len),
                              kFeatureIoctlTimeoutMs, io_event.handle, nullptr, io_err,
                              cancelled)) {
                s += L"  " + std::to_wstring(len) + L"B 读取失败：" + Win32ErrorFromCode(io_err) +
                     L"\n";
                continue;
            }
            s += L"  " + std::to_wstring(len) + L"B 取反帧响应：" +
                 Hex(rsp, (std::min)(len, static_cast<size_t>(24))) + L"\n";
            unsigned char payload[kFeatureLenNative];
            const size_t payload_len = len - 2;
            bool all_zero = true;
            for (size_t i = 0; i < payload_len; ++i) {
                payload[i] = rsp[i + 2] ^ 0xFF;
                if (payload[i] != 0) all_zero = false;
            }
            s += L"  " + std::to_wstring(len) + L"B 解码载荷：" +
                 Hex(payload, (std::min)(payload_len, static_cast<size_t>(16))) + L"\n";
            Reading r;
            if (all_zero) {
                // 设备空闲时会原样回显请求帧，解出来就是一堆 0，别当成「电量 0%」。
                s += L"  " + std::to_wstring(len) +
                     L"B 载荷全 0：设备未响应（回显了请求帧），唤醒设备后重试\n";
            } else if (ParsePayload(payload, payload_len, r) && r.vid != 0) {
                wchar_t line[256];
                swprintf_s(line, L"  %zuB 解析：vid=%04X pid=%04X fw=%u flags=%02X 电量=%d%% 充电=%d\n",
                           len, r.vid, r.pid, r.firmware, r.flags, r.battery, r.charging);
                s += line;
            } else {
                s += L"  " + std::to_wstring(len) +
                     L"B 解析失败：身份字段为 0，设备可能还没准备好\n";
            }
        }
        CloseHandle(dev);
    }
    return s;
}

}  // namespace hid
