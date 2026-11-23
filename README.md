# 电量岛 · Battery Island

[TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor) 插件：把 2.4G 无线外设的剩余电量直接显示在
任务栏上，跟网速、CPU、内存并排。

内置支持 **迈从 MCHOSE L7 Pro**（接收器 `5253:1020`）与 **狼蛛 AULA F98 Pro**（2.4G 接收器 `05AC:024F`），
其它型号可以在「插件选项」里添加。

> 非官方工具，与设备厂商无关。插件只发送读取命令，不写入 DPI、灯效、按键或任何配置。

```
鼠标 85%  │  键盘 60%  │  ↓ 1.2MB/s  │  CPU 8%
```

## 显示项目

装好插件后，在任务栏窗口右键 →「显示设置」里勾选需要显示的项目：

| 项目 | 说明 |
| --- | --- |
| 鼠标电量 | 所有在线鼠标里的最低电量，如 `85%` |
| 键盘电量 | 所有在线键盘里的最低电量 |
| 耳机电量 | 所有在线耳机里的最低电量 |
| 外设最低电量 | 全部在线设备里的最低电量，适合只放一个项目（任务栏上显示为「外设电量」） |

细节：

- 完全交给 TrafficMonitor 绘制，跟随皮肤、字体、字号、颜色与对齐方式；
- 数值宽度按主程序的「不显示百分号」「数值与单位加空格」设置自动对齐；
- 打开「显示状态条」时，电量会画成项目背后的进度条；
- 几乎不吃性能：轮询在插件自己的线程里，记住可用报文后每次只发一帧（约 30 ms）；
  TrafficMonitor 每秒的回调只在设置变化时才重新格式化，平时一次原子读就返回；
- 鼠标悬停在任务栏窗口上，提示里会列出每台设备的名称、电量与状态（已连接 / 充电中 / 上次读数）；
- 右键菜单 →「插件」→「电量岛」里有「立即刷新电量」「打开日志」两个命令（选项用主程序自带的那个，避免重复）；

## 安装

1. 确认 TrafficMonitor 的位数：任务管理器里 `TrafficMonitor.exe` 后面带 `(32 位)` 就是 32 位，否则是 64 位。
2. 把对应位数的 `BatteryIsland.dll` 复制到 TrafficMonitor 的 `plugins` 目录：
   - 安装版：`C:\Program Files\TrafficMonitor\plugins\`
   - 便携版：`<程序目录>\plugins\`
3. 重启 TrafficMonitor（托盘图标右键 → 退出，再打开）。
4. 任务栏窗口右键 →「显示设置」，在显示项目里勾选「鼠标电量」等项目。

卸载：退出 TrafficMonitor，删掉 `plugins\BatteryIsland.dll` 即可。

> 插件是 DLL，必须与主程序位数一致；位数不对时 TrafficMonitor 会静默跳过，只在插件列表里显示加载失败。

## 设置

所有设置都在**插件选项对话框**里，不用改任何文件：

- 主窗口右键 →「插件」→「电量岛」→「插件选项」（任务栏窗口右键菜单里没有插件子菜单）

可设置项：

| 项 | 说明 |
| --- | --- |
| 轮询间隔 | 读一次电量的间隔，5–3600 秒，默认 30 秒。改完立即生效 |
| 演示模式 | 不读硬件，用示例设备预览显示效果 |
| 额外设备 | 内置的迈从 / 狼蛛会自动识别，这里只加其它型号：「添加…」填 VID / PID（十六进制）、Usage Page（可留空）、显示名称 |

对话框底部会实时显示当前读数，改完点「确定」即保存并立刻重扫一次，「立即刷新」可以马上重读。

设置由插件自己保存在 TrafficMonitor 分配的插件配置目录（`OnExtenedInfo(EI_CONFIG_DIR)`）：

- 安装版：`%APPDATA%\TrafficMonitor\plugins\BatteryIsland.ini`
- 便携版：`<程序目录>\plugins\BatteryIsland.ini`

运行日志在同目录的 `battery-island.log`（超过 512 KB 停止写入），右键菜单里的「打开日志」可以直接看。

## 构建

环境：Windows 10 / 11 + Visual Studio「使用 C++ 的桌面开发」工作负载（含 Windows SDK）。

```bat
build.bat
```

产出：

```
build\x64\BatteryIsland.dll            64 位插件
build\x64\battery-island-cli.exe       64 位诊断工具
build\x86\BatteryIsland.dll            32 位插件
build\x86\battery-island-cli.exe       32 位诊断工具
```

只编一个位数：`build.bat x64` 或 `build.bat x86`。脚本会用 `vswhere` 找 VS 并调用 `vcvarsall.bat`；
已经在「x64 Native Tools 命令提示符」里的话会跳过这一步。

编译选项里带了 `/utf-8`：源码是 UTF-8，不加的话 MSVC 会按 GBK 解析中文注释，可能吃掉换行导致莫名其妙的语法错误。

## 命令行诊断

```
battery-island-cli --read     实机读一次电量，写入 battery-island-reading.txt
battery-island-cli --dump     导出候选 HID 接口与原始报告到 battery-island-dump.txt
```

换设备 / 换固件后核对字节用。它只做诊断：如果 exe 同目录放了一份 `BatteryIsland.ini`（插件那份设置的副本），会连带自定义设备一起试。

## 数据格式

### 迈从 L7 Pro（HID Feature Report）

Report ID `0x11`、命令 `0x06`、65 字节帧，载荷逐字节取反。

```text
请求：11 F9 FF×63
响应：11 F9 <payload ^ 0xFF>

payload[0..2]  vid        payload[2..4]  设备 pid
payload[4..8]  固件       payload[8]     连接状态
payload[9]     电量 %     payload[10]    充电状态
```

部分固件的报告长度是 21 字节，两种长度都会尝试。

设备空闲时会把写入的帧原样回显，读取需要成对 Set / Get 并重试；休眠时显示 `--`，唤醒后自动恢复。

### 狼蛛 F98 Pro（2.4G 接收器中断报告）

接收器没有任何 Feature Report，电量走 32 字节的厂商自定义集合（UsagePage `0xFF60`）。

```text
请求：00 20 01 00 00 …            33 字节，首字节是 Report ID
响应：20 01 00 64 00 … 85          0x64 = 100%，末字节是前面所有字节之和
         └ 帧头  └ 电量
```

该协议只回报电量，没有充电位，所以状态显示「已连接」而不是「充电中」。
键盘休眠时接收器不转发查询，敲任意键即恢复。

## 常见问题

| 现象 | 处理 |
| --- | --- |
| 显示项目里找不到「鼠标电量」 | 确认 DLL 位数与 TrafficMonitor 一致；看 `plugins\battery-island.log` 有没有「已被 TrafficMonitor 加载」 |
| 一直显示 `--` | 唤醒设备（敲一下键盘 / 动一下鼠标）；退出厂商驱动（如 M HUB）后点「立即刷新电量」 |
| 电量长时间不变 | 在「插件选项」里把轮询间隔调小，或点「立即刷新电量」 |
| 其它型号读不到 | 用 `battery-island-cli --dump` 看原始报告，再到「插件选项 → 添加…」里填 vid/pid/usage_page |

## 目录结构

```
src\plugin.cpp        插件主体：ITMPlugin / IPluginItem 实现、轮询线程、文本格式化
src\plugin_api.h      TrafficMonitor 插件接口声明（与上游 ABI 对齐）
src\hid.cpp           设备枚举 + 两套电量协议
src\options.cpp       插件选项对话框（含二级的设备编辑对话框）
src\plugin.rc         对话框资源（布局与中文文案）
src\settings.cpp      设置对象与插件目录下的 ini 读写
src\icon.cpp          插件图标（16px，4 倍超采样绘制）
src\diag.cpp          命令行诊断工具
```

## License

[MIT](LICENSE) © 2026 RyanYao6
