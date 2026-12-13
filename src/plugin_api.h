// TrafficMonitor 插件接口（ABI 与上游 include/PluginInterface.h 一致）。
//
// 这里按 ABI 重新声明，而不是直接拷贝上游头文件：一是只需要本插件用到的部分，
// 二是上游头文件带 GPL 声明，而本项目是 MIT。虚函数的**声明顺序**必须与上游
// 完全一致——主程序是按虚表下标调用的，多一个少一个都会在别人的进程里崩。
//
// 参考：https://github.com/zhongyang219/TrafficMonitor/blob/master/include/PluginInterface.h
#pragma once

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4100)  // 接口基类的默认空实现无需引用全部形参
#endif

class IPluginItem;
class IPluginDrawer;
class ITrafficMonitor;

// 插件显示项目。主程序按用户勾选情况逐个绘制。
class IPluginItem {
public:
    virtual const wchar_t* GetItemName() const = 0;
    virtual const wchar_t* GetItemId() const = 0;
    virtual const wchar_t* GetItemLableText() const = 0;
    virtual const wchar_t* GetItemValueText() const = 0;
    virtual const wchar_t* GetItemValueSampleText() const = 0;

    virtual bool IsCustomDraw() const { return false; }
    virtual int GetItemWidth() const { return 0; }
    virtual void DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) {}
    virtual int GetItemWidthEx(void* hDC) const { return 0; }

    enum MouseEventType {
        MT_LCLICKED,
        MT_RCLICKED,
        MT_DBCLICKED,
        MT_WHEEL_UP,
        MT_WHEEL_DOWN,
    };
    enum MouseEventFlag {
        MF_TASKBAR_WND = 1 << 0,
    };
    virtual int OnMouseEvent(MouseEventType type, int x, int y, void* hWnd, int flag) { return 0; }

    enum KeyboardEventFlag {
        KF_TASKBAR_WND = 1 << 0,
    };
    // 注意：上游函数名里的 Keboard 是拼写错误，为了对齐虚表只能照抄。
    virtual int OnKeboardEvent(int key, bool ctrl, bool shift, bool alt, void* hWnd, int flag) {
        return 0;
    }

    enum ItemInfoType {
        II_RESERVED = 0,
    };
    virtual void* OnItemInfo(ItemInfoType type, void* para1, void* para2) { return nullptr; }

    virtual int IsDrawResourceUsageGraph() const { return 0; }
    virtual float GetResourceUsageGraphValue() const { return 0.0f; }
    virtual bool DrawItemEx(IPluginDrawer* drawer, int x, int y, int w, int h, bool dark_mode) {
        return false;
    }
    virtual int IsDoubleLineExclusive() const { return 0; }
};

class ITMPlugin {
public:
    virtual int GetAPIVersion() const { return 8; }
    virtual IPluginItem* GetItem(int index) = 0;
    virtual void DataRequired() = 0;

    enum OptionReturn {
        OR_OPTION_CHANGED,
        OR_OPTION_UNCHANGED,
        OR_OPTION_NOT_PROVIDED,
    };
    virtual OptionReturn ShowOptionsDialog(void* hParent) { return OR_OPTION_NOT_PROVIDED; }

    enum PluginInfoIndex {
        TMI_NAME,
        TMI_DESCRIPTION,
        TMI_AUTHOR,
        TMI_COPYRIGHT,
        TMI_VERSION,
        TMI_URL,
        TMI_MAX,
    };
    virtual const wchar_t* GetInfo(PluginInfoIndex index) = 0;

    struct MonitorInfo;  // 主程序的监控数据，本插件用不到
    virtual void OnMonitorInfo(const MonitorInfo& monitor_info) {}

    virtual const wchar_t* GetTooltipInfo() { return L""; }

    enum ExtendedInfoIndex {
        EI_LABEL_TEXT_COLOR,
        EI_VALUE_TEXT_COLOR,
        EI_DRAW_TASKBAR_WND,
        EI_NAIN_WND_NET_SPEED_SHORT_MODE,
        EI_MAIN_WND_SPERATE_WITH_SPACE,
        EI_MAIN_WND_UNIT_BYTE,
        EI_MAIN_WND_UNIT_SELECT,
        EI_MAIN_WND_NOT_SHOW_UNIT,
        EI_MAIN_WND_NOT_SHOW_PERCENT,
        EI_TASKBAR_WND_NET_SPEED_SHORT_MODE,
        EI_TASKBAR_WND_SPERATE_WITH_SPACE,
        EI_TASKBAR_WND_VALUE_RIGHT_ALIGN,
        EI_TASKBAR_WND_NET_SPEED_WIDTH,
        EI_TASKBAR_WND_UNIT_BYTE,
        EI_TASKBAR_WND_UNIT_SELECT,
        EI_TASKBAR_WND_NOT_SHOW_UNIT,
        EI_TASKBAR_WND_NOT_SHOW_PERCENT,
        EI_CONFIG_DIR,
    };
    virtual void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) {}

    virtual void* GetPluginIcon() { return nullptr; }
    virtual int GetCommandCount() { return 0; }
    virtual const wchar_t* GetCommandName(int command_index) { return nullptr; }
    virtual void* GetCommandIcon(int command_index) { return nullptr; }
    virtual void OnPluginCommand(int command_index, void* hWnd, void* para) {}
    virtual int IsCommandChecked(int command_index) { return 0; }
    virtual void OnInitialize(ITrafficMonitor* pApp) {}
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif
