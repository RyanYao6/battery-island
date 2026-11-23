#include "hid.h"

#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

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

std::wstring Win32Error() {
    DWORD code = GetLastError();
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

/// 路径里的 `&mi_0X` 就是 USB 接口号（AULA 接收器要用它区分 3 / 4 号集合）。
int ParseInterfaceNumber(const std::wstring& path) {
    size_t pos = path.find(L"&mi_");
    if (pos == std::wstring::npos || pos + 6 > path.size()) return 0;
    int value = 0;
    for (size_t i = pos + 4; i < pos + 6; ++i) {
        wchar_t ch = path[i];
        int digit = -1;
        if (ch >= L'0' && ch <= L'9') digit = ch - L'0';
        else if (ch >= L'a' && ch <= L'f') digit = ch - L'a' + 10;
        else if (ch >= L'A' && ch <= L'F') digit = ch - L'A' + 10;
        if (digit < 0) return 0;
        value = value * 16 + digit;
    }
    return value;
}

/// 阻塞读 / 写：句柄用 FILE_FLAG_OVERLAPPED 打开，这里自己等事件，才能设超时。
int ReadTimeout(HANDLE dev, unsigned char* buf, DWORD len, DWORD timeout_ms) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return 0;

    DWORD read = 0;
    BOOL ok = ReadFile(dev, buf, len, &read, &ov);
    int result = 0;
    if (ok) {
        result = static_cast<int>(read);
    } else if (GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout_ms) == WAIT_OBJECT_0 &&
            GetOverlappedResult(dev, &ov, &read, FALSE)) {
            result = static_cast<int>(read);
        } else {
            CancelIoEx(dev, &ov);
            WaitForSingleObject(ov.hEvent, 100);
        }
    }
    CloseHandle(ov.hEvent);
    return result;
}

bool WriteTimeout(HANDLE dev, const unsigned char* buf, DWORD len, DWORD timeout_ms) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;

    DWORD written = 0;
    BOOL ok = WriteFile(dev, buf, len, &written, &ov);
    bool result = ok != FALSE;
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout_ms) == WAIT_OBJECT_0) {
            result = GetOverlappedResult(dev, &ov, &written, FALSE) != FALSE;
        } else {
            CancelIoEx(dev, &ov);
            WaitForSingleObject(ov.hEvent, 100);
        }
    }
    CloseHandle(ov.hEvent);
    return result;
}

HANDLE OpenDevice(const std::wstring& path, bool overlapped) {
    DWORD flags = overlapped ? FILE_FLAG_OVERLAPPED : 0;
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, flags,
                       nullptr);
}

/// 解析迈从载荷（前 11 字节有效）。
bool ParsePayload(const std::vector<unsigned char>& d, Reading& out) {
    if (d.size() < 11) return false;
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
    int value = d[pos + 3];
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

bool TryFeatureRead(HANDLE dev, uint8_t rid, bool inverted, size_t len, Reading& out,
                    std::wstring& err, int attempts) {
    std::vector<unsigned char> req(len, inverted ? 0xFF : 0x00);
    req[0] = rid;
    req[1] = static_cast<unsigned char>(kCmdDeviceStatus ^ (inverted ? 0xFF : 0x00));
    const unsigned char inv = inverted ? 0xFF : 0x00;
    std::wstring last_raw;

    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (!HidD_SetFeature(dev, req.data(), static_cast<DWORD>(req.size()))) {
            err = L"发送 0x11/0x06 失败：" + Win32Error();
            return false;
        }
        Sleep(25);

        std::vector<unsigned char> rsp(len, 0);
        rsp[0] = rid;
        if (!HidD_GetFeature(dev, rsp.data(), static_cast<DWORD>(rsp.size()))) {
            err = L"读取 Feature Report 失败：" + Win32Error();
            return false;
        }
        last_raw = Hex(rsp.data(), (std::min)(rsp.size(), static_cast<size_t>(24)));

        // 设备不响应时会把刚写进去的帧原样回显，必须排除这种「假成功」。
        const bool echoed = std::memcmp(rsp.data(), req.data(), req.size()) == 0;
        const bool echo_ok = rsp.size() >= 2 && ((rsp[1] ^ inv) == kCmdDeviceStatus);
        bool any_nonzero = false;
        for (size_t i = 2; i < rsp.size(); ++i) {
            if (rsp[i] != 0) {
                any_nonzero = true;
                break;
            }
        }

        if (echo_ok && !echoed && any_nonzero) {
            std::vector<unsigned char> payload(rsp.size() - 2);
            for (size_t i = 2; i < rsp.size(); ++i) payload[i - 2] = rsp[i] ^ inv;
            if (ParsePayload(payload, out) && out.vid != 0 && out.battery <= 100) {
                out.inverted = inverted;
                out.frame_len = len;
                out.raw = last_raw;
                return true;
            }
        }
        Sleep(25 + 30 * attempt);
    }

    err = L"0x" + std::to_wstring(rid) + L" 帧长 " + std::to_wstring(len) +
          (inverted ? L" 取反" : L" 原样") + L"：" + std::to_wstring(attempts) +
          L" 次重试后无有效响应（最后一帧 " + last_raw + L"）";
    return false;
}

bool ReadFeature(HANDLE dev, const Candidate& c, Reading& out, std::wstring& err) {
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

    std::vector<Combo> order;
    if (has_cached) order.push_back(cached);
    for (const auto& combo : combos) {
        if (has_cached && combo.inverted == cached.inverted && combo.len == cached.len) continue;
        order.push_back(combo);
    }

    std::wstring errors;
    bool first = true;
    for (const auto& combo : order) {
        std::wstring one;
        // 第一条给足重试（设备可能刚唤醒）；其余组合只做少量尝试，
        // 免得设备睡着时每轮都白等四五秒。
        const int attempts = first ? 8 : 2;
        if (TryFeatureRead(dev, kReportShort, combo.inverted, combo.len, out, one, attempts)) {
            {
                std::lock_guard<std::mutex> lock(g_combo_mutex);
                g_combo_cache[key] = combo;
            }
            out.label = c.Label() + L" | RAW " + out.raw;
            return true;
        }
        if (!errors.empty()) errors += L"；";
        errors += one;
        first = false;
    }
    err = errors;
    return false;
}

bool ReadAula(HANDLE dev, const Candidate& c, Reading& out, std::wstring& err) {
    // [Report ID 0x00][20 01][00] 其余填充
    std::vector<unsigned char> frame(kAulaReportLen, 0);
    frame[1] = kAulaCmd0;
    frame[2] = kAulaCmd1;

    std::wstring last_raw;
    for (int attempt = 0; attempt < 6; ++attempt) {
        // 丢掉可能积压的上报，避免把上一轮的应答当成本次结果。
        unsigned char junk[64];
        while (ReadTimeout(dev, junk, sizeof(junk), 10) > 0) {
        }

        if (!WriteTimeout(dev, frame.data(), static_cast<DWORD>(frame.size()), 500)) {
            err = L"发送电量查询失败：" + Win32Error();
            return false;
        }
        Sleep(30);

        unsigned char buf[kAulaReportLen] = {};
        int n = ReadTimeout(dev, buf, sizeof(buf), 600);
        if (n >= 4) {
            last_raw = Hex(buf, (std::min)(n, 16));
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
                out.raw = last_raw;
                out.label = c.Label() + L" | RAW " + last_raw;
                return true;
            }
        }
        Sleep(40 + 40 * attempt);
    }
    err = L"狼蛛查询 6 次后仍无有效应答（最后一帧：" + last_raw + L"）";
    return false;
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

    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &interface_data); ++i) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &interface_data, nullptr, 0, &needed, nullptr);
        if (needed == 0) continue;

        std::vector<unsigned char> buffer(needed);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buffer.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        SP_DEVINFO_DATA device_info{};
        device_info.cbSize = sizeof(device_info);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &interface_data, detail, needed, nullptr,
                                              &device_info))
            continue;

        std::wstring path = detail->DevicePath;

        HANDLE dev = OpenDevice(path, false);
        if (dev == INVALID_HANDLE_VALUE) {
            // 系统独占的键盘 / 鼠标集合打不开，也不可能有厂商电量协议，直接跳过。
            dev = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
            if (dev == INVALID_HANDLE_VALUE) continue;
        }

        HIDD_ATTRIBUTES attrs{};
        attrs.Size = sizeof(attrs);
        if (!HidD_GetAttributes(dev, &attrs)) {
            CloseHandle(dev);
            continue;
        }

        uint16_t usage_page = 0;
        uint16_t usage = 0;
        PHIDP_PREPARSED_DATA preparsed = nullptr;
        if (HidD_GetPreparsedData(dev, &preparsed) && preparsed) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS) {
                usage_page = caps.UsagePage;
                usage = caps.Usage;
            }
            HidD_FreePreparsedData(preparsed);
        }

        wchar_t product[256] = {};
        HidD_GetProductString(dev, product, sizeof(product));
        CloseHandle(dev);

        const uint16_t vid = attrs.VendorID;
        const uint16_t pid = attrs.ProductID;
        const std::wstring product_name = product;

        const auto extra_match = std::find_if(
            extra.begin(), extra.end(), [&](const ExtraDevice& e) {
                return e.vid == vid && (e.pid == pid || e.pid == 0);
            });
        const bool has_extra = extra_match != extra.end();

        // ---- 狼蛛 AULA 接收器：只有中断报告，没有 Feature Report ----
        if (vid == kAulaVid && pid == kAulaPid && usage_page == kAulaUsagePage) {
            Candidate c;
            c.path = path;
            c.vid = vid;
            c.pid = pid;
            c.usage_page = usage_page;
            c.usage = usage;
            c.iface = ParseInterfaceNumber(path);
            c.product = product_name;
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

        if (!vendor_known && !has_extra) continue;
        if (!page_ok && !pid_ok && !has_extra) continue;

        // 实测：配置集合是 UsagePage 0xFF01（mi_02&col02），
        // 0xFF0B 是同一接收器的另一个集合，不响应 0x06，排在后面。
        int priority;
        if (usage_page == 0xFF01 && pid_ok) priority = 0;
        else if (page_ok && pid_ok) priority = 1;
        else if (page_ok) priority = 2;
        else if (has_extra) priority = 3;
        else priority = 4;

        Candidate c;
        c.path = path;
        c.vid = vid;
        c.pid = pid;
        c.usage_page = usage_page;
        c.usage = usage;
        c.iface = ParseInterfaceNumber(path);
        c.product = product_name;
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

bool ReadBattery(const Candidate& c, Reading& out, std::wstring& err) {
    HANDLE dev = OpenDevice(c.path, true);
    if (dev == INVALID_HANDLE_VALUE) {
        err = L"打开接口失败：" + Win32Error();
        return false;
    }
    const bool ok = (c.protocol == Protocol::AulaRaw) ? ReadAula(dev, c, out, err)
                                                      : ReadFeature(dev, c, out, err);
    CloseHandle(dev);
    return ok;
}

std::wstring Dump(const std::vector<ExtraDevice>& extra) {
    std::wstring s;
    const auto list = FindCandidates(extra);
    s += L"共找到 " + std::to_wstring(list.size()) + L" 个候选接口\n";

    for (const auto& c : list) {
        s += L"\n- " + c.Label() + L"\n  path: " + c.path + L"\n";

        if (c.protocol == Protocol::AulaRaw) {
            HANDLE dev = OpenDevice(c.path, true);
            if (dev == INVALID_HANDLE_VALUE) {
                s += L"  打开失败：" + Win32Error() + L"\n";
                continue;
            }
            std::vector<unsigned char> frame(kAulaReportLen, 0);
            frame[1] = kAulaCmd0;
            frame[2] = kAulaCmd1;
            if (WriteTimeout(dev, frame.data(), static_cast<DWORD>(frame.size()), 500)) {
                Sleep(40);
                unsigned char rsp[kAulaReportLen] = {};
                int n = ReadTimeout(dev, rsp, sizeof(rsp), 600);
                if (n >= 4) {
                    s += L"  查询帧：" + Hex(frame.data(), 4) + L"\n";
                    s += L"  应答：" + Hex(rsp, (std::min)(n, 20)) + L"\n";
                    int battery = 0;
                    s += ParseAula(rsp, n, battery)
                             ? (L"  解析：电量=" + std::to_wstring(battery) + L"%\n")
                             : L"  解析：帧头或校验不匹配\n";
                } else {
                    s += L"  无应答\n";
                }
            } else {
                s += L"  发送失败：" + Win32Error() + L"\n";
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
            std::vector<unsigned char> req(len, 0xFF);
            req[0] = kReportShort;
            req[1] = static_cast<unsigned char>(kCmdDeviceStatus ^ 0xFF);
            if (!HidD_SetFeature(dev, req.data(), static_cast<DWORD>(req.size()))) {
                s += L"  " + std::to_wstring(len) + L"B 发送失败：" + Win32Error() + L"\n";
                continue;
            }
            Sleep(40);
            std::vector<unsigned char> rsp(len, 0);
            rsp[0] = kReportShort;
            if (!HidD_GetFeature(dev, rsp.data(), static_cast<DWORD>(rsp.size()))) {
                s += L"  " + std::to_wstring(len) + L"B 读取失败：" + Win32Error() + L"\n";
                continue;
            }
            s += L"  " + std::to_wstring(len) + L"B 取反帧响应：" +
                 Hex(rsp.data(), (std::min)(rsp.size(), static_cast<size_t>(24))) + L"\n";
            std::vector<unsigned char> payload(rsp.size() - 2);
            for (size_t i = 2; i < rsp.size(); ++i) payload[i - 2] = rsp[i] ^ 0xFF;
            s += L"  " + std::to_wstring(len) + L"B 解码载荷：" +
                 Hex(payload.data(), (std::min)(payload.size(), static_cast<size_t>(16))) + L"\n";
            Reading r;
            const bool all_zero =
                std::all_of(payload.begin(), payload.end(), [](unsigned char b) { return b == 0; });
            if (all_zero) {
                // 设备空闲时会原样回显请求帧，解出来就是一堆 0，别当成「电量 0%」。
                s += L"  " + std::to_wstring(len) +
                     L"B 载荷全 0：设备未响应（回显了请求帧），唤醒设备后重试\n";
            } else if (ParsePayload(payload, r) && r.vid != 0) {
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
