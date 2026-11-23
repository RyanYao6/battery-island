// 2.4G 无线外设电量读取（Win32 HID，不依赖第三方库）。
//
// 目前支持两套协议：
//
//   迈从 MCHOSE L7 Pro —— HID Feature Report
//     请求：11 F9 FF×63              （命令字与填充字节逐字节取反）
//     响应：11 F9 <payload ^ 0xFF>
//       payload[0..2] vid u16 LE   payload[2..4] 设备 pid
//       payload[4..8] 固件 u32 LE  payload[8]    连接状态
//       payload[9]    电量 %        payload[10]   充电状态
//
//   狼蛛 AULA F98 Pro —— 接收器中断报告
//     请求（33 字节）：00 20 01 00 00 …
//     响应（33 字节）：20 01 00 64 00 … 85
//        └ 帧头        └ 电量   └ 校验和 = 前面所有字节之和
//
// 只发送读取命令，不写入 DPI / 灯效 / 按键或任何配置。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hid {

/// 配置里额外声明的设备。
struct ExtraDevice {
    uint16_t vid = 0;
    uint16_t pid = 0;  // 0 = 该 VID 下所有设备都尝试
    bool has_usage_page = false;
    uint16_t usage_page = 0;
    std::wstring name;
};

enum class Protocol {
    Feature,   // 迈从特征报告 0x11 / 0x06
    AulaRaw,   // 狼蛛 2.4G 接收器中断报告查询
};

/// 一个可用于尝试通信的 HID 集合。
struct Candidate {
    std::wstring path;
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint16_t usage_page = 0;
    uint16_t usage = 0;
    int iface = 0;
    std::wstring product;
    Protocol protocol = Protocol::Feature;
    bool keyboard = false;
    int priority = 0;
    std::wstring display_name;  // 来自配置的设备名

    std::wstring Label() const;
};

/// 一次成功读取的结果。
struct Reading {
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint32_t firmware = 0;
    uint8_t flags = 0;
    int battery = -1;
    int charging = 0;
    bool inverted = false;
    size_t frame_len = 0;
    std::wstring raw;    // 原始响应帧（十六进制，便于核对固件差异）
    std::wstring label;  // 接口 + 原始帧
};

std::vector<Candidate> FindCandidates(const std::vector<ExtraDevice>& extra);

/// 打开接口并读一次电量。失败时 `err` 里是给日志看的原因。
bool ReadBattery(const Candidate& c, Reading& out, std::wstring& err);

/// 诊断：列出候选接口并打印原始报告（给命令行工具用）。
std::wstring Dump(const std::vector<ExtraDevice>& extra);

}  // namespace hid
