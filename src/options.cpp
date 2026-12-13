// 插件选项对话框：轮询间隔、演示模式、额外设备列表。
//
// 对话框只操作一份 Settings 副本，点「确定」后由调用方交给 ApplySettings()
// 统一保存，并让轮询线程按新参数工作。
#include "options.h"

#include <windows.h>
#include <commctrl.h>

#include <string>
#include <vector>

#include "app_state.h"
#include "resource.h"
#include "settings.h"
#include "util.h"

namespace {

constexpr UINT_PTR kStatusTimer = 1;

struct OptionsCtx {
    Settings settings;
    std::wstring last_status;
};

struct DeviceCtx {
    hid::ExtraDevice device;
    bool adding = true;
};

OptionsCtx* options_ctx(HWND dlg) {
    return reinterpret_cast<OptionsCtx*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
}

DeviceCtx* device_ctx(HWND dlg) {
    return reinterpret_cast<DeviceCtx*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
}

std::wstring DeviceLabel(const hid::ExtraDevice& device) {
    wchar_t id_buf[64];
    if (device.has_usage_page) {
        swprintf_s(id_buf, L"%04X:%04X  0x%04X", device.vid, device.pid, device.usage_page);
    } else {
        swprintf_s(id_buf, L"%04X:%04X", device.vid, device.pid);
    }
    if (device.name.empty()) return id_buf;
    return device.name + L"  (" + id_buf + L")";
}

/// 十六进制解析，允许带 0x 前缀，非法或超出 16 位返回 false。
bool ParseHex(const std::wstring& text, unsigned& out) {
    std::wstring trimmed;
    for (wchar_t c : text) {
        if (!iswspace(c)) trimmed.push_back(c);
    }
    if (trimmed.empty()) return false;
    if (trimmed.size() > 2 && trimmed[0] == L'0' && (trimmed[1] == L'x' || trimmed[1] == L'X')) {
        trimmed = trimmed.substr(2);
    }
    if (trimmed.empty()) return false;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long value = std::wcstoul(trimmed.c_str(), &end, 16);
    if (errno != 0 || end == trimmed.c_str() || *end != L'\0' || value > 0xFFFF) return false;
    out = static_cast<unsigned>(value);
    return true;
}

void FillList(HWND dlg, OptionsCtx* ctx) {
    HWND list = GetDlgItem(dlg, IDC_DEVICES);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < ctx->settings.extra.size(); ++i) {
        const std::wstring label = DeviceLabel(ctx->settings.extra[i]);
        const LRESULT index = SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (index >= 0) SendMessageW(list, LB_SETITEMDATA, index, static_cast<LPARAM>(i));
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
}

int SelectedIndex(HWND dlg) {
    const LRESULT sel = SendDlgItemMessageW(dlg, IDC_DEVICES, LB_GETCURSEL, 0, 0);
    if (sel < 0) return -1;
    const LRESULT data = SendDlgItemMessageW(dlg, IDC_DEVICES, LB_GETITEMDATA, sel, 0);
    if (data == LB_ERR) return -1;
    return static_cast<int>(data);
}

void UpdateButtons(HWND dlg) {
    const bool has_selection = SelectedIndex(dlg) >= 0;
    EnableWindow(GetDlgItem(dlg, IDC_EDIT), has_selection);
    EnableWindow(GetDlgItem(dlg, IDC_DEL), has_selection);
}

void UpdateStatus(HWND dlg) {
    auto* ctx = options_ctx(dlg);
    const std::wstring text = StatusLine();
    if (ctx && ctx->last_status == text) return;
    if (ctx) ctx->last_status = text;
    SetDlgItemTextW(dlg, IDC_STATUS, text.c_str());
}

/// 设备编辑对话框。返回 true 表示用户点了「确定」。
bool EditDevice(HWND parent, hid::ExtraDevice& inout, bool adding) {
    DeviceCtx ctx;
    ctx.device = inout;
    ctx.adding = adding;

    const INT_PTR result = DialogBoxParamW(PluginModule(), MAKEINTRESOURCEW(IDD_DEVICE), parent,
                                           [](HWND dlg, UINT msg, WPARAM wparam,
                                              LPARAM lparam) -> INT_PTR {
                                               switch (msg) {
                                                   case WM_INITDIALOG: {
                                                       auto* ctx =
                                                           reinterpret_cast<DeviceCtx*>(lparam);
                                                       SetWindowLongPtrW(
                                                           dlg, GWLP_USERDATA,
                                                           reinterpret_cast<LONG_PTR>(ctx));
                                                       SendDlgItemMessageW(
                                                           dlg, IDC_VID, EM_SETCUEBANNER, TRUE,
                                                           reinterpret_cast<LPARAM>(
                                                               L"十六进制，如 5253"));
                                                       SendDlgItemMessageW(
                                                           dlg, IDC_PID, EM_SETCUEBANNER, TRUE,
                                                           reinterpret_cast<LPARAM>(
                                                               L"十六进制，0 表示全部"));
                                                       SendDlgItemMessageW(
                                                           dlg, IDC_PAGE, EM_SETCUEBANNER, TRUE,
                                                           reinterpret_cast<LPARAM>(
                                                               L"选填，留空不限制"));
                                                       SendDlgItemMessageW(
                                                           dlg, IDC_NAME, EM_SETCUEBANNER, TRUE,
                                                           reinterpret_cast<LPARAM>(L"选填"));
                                                       if (!ctx->adding) {
                                                           SetWindowTextW(dlg, L"编辑设备");
                                                           wchar_t buffer[16];
                                                           swprintf_s(buffer, L"%04X",
                                                                      ctx->device.vid);
                                                           SetDlgItemTextW(dlg, IDC_VID, buffer);
                                                           swprintf_s(buffer, L"%04X",
                                                                      ctx->device.pid);
                                                           SetDlgItemTextW(dlg, IDC_PID, buffer);
                                                           if (ctx->device.has_usage_page) {
                                                               swprintf_s(buffer, L"%04X",
                                                                          ctx->device.usage_page);
                                                               SetDlgItemTextW(dlg, IDC_PAGE, buffer);
                                                           }
                                                           SetDlgItemTextW(dlg, IDC_NAME,
                                                                           ctx->device.name.c_str());
                                                       }
                                                       SetFocus(GetDlgItem(dlg, IDC_VID));
                                                       return FALSE;
                                                   }
                                                   case WM_COMMAND: {
                                                       const int id = LOWORD(wparam);
                                                       if (id == IDCANCEL) {
                                                           EndDialog(dlg, IDCANCEL);
                                                           return TRUE;
                                                       }
                                                       if (id != IDOK) return FALSE;

                                                       auto* ctx = device_ctx(dlg);
                                                       wchar_t vid_text[32] = {};
                                                       wchar_t pid_text[32] = {};
                                                       wchar_t page_text[32] = {};
                                                       wchar_t name_text[256] = {};
                                                       GetDlgItemTextW(dlg, IDC_VID, vid_text, 32);
                                                       GetDlgItemTextW(dlg, IDC_PID, pid_text, 32);
                                                       GetDlgItemTextW(dlg, IDC_PAGE, page_text, 32);
                                                       GetDlgItemTextW(dlg, IDC_NAME, name_text, 256);

                                                       unsigned vid = 0;
                                                       if (!ParseHex(vid_text, vid) || vid == 0) {
                                                           MessageBoxW(dlg, L"请输入有效的十六进制 VID。",
                                                                       L"电量岛", MB_ICONWARNING);
                                                           SetFocus(GetDlgItem(dlg, IDC_VID));
                                                           return TRUE;
                                                       }
                                                       unsigned pid = 0;
                                                       if (!ParseHex(pid_text, pid)) {
                                                           MessageBoxW(dlg, L"请输入有效的十六进制 PID（0 表示全部）。",
                                                                       L"电量岛", MB_ICONWARNING);
                                                           SetFocus(GetDlgItem(dlg, IDC_PID));
                                                           return TRUE;
                                                       }
                                                       unsigned page = 0;
                                                       const bool has_page =
                                                           page_text[0] != L'\0' &&
                                                           !(page_text[0] == L'0' && page_text[1] == L'\0');
                                                       if (has_page && !ParseHex(page_text, page)) {
                                                           MessageBoxW(dlg, L"请输入有效的十六进制 Usage Page，或留空。",
                                                                       L"电量岛", MB_ICONWARNING);
                                                           SetFocus(GetDlgItem(dlg, IDC_PAGE));
                                                           return TRUE;
                                                       }

                                                       ctx->device.vid = static_cast<uint16_t>(vid);
                                                       ctx->device.pid = static_cast<uint16_t>(pid);
                                                       ctx->device.has_usage_page = has_page;
                                                       ctx->device.usage_page =
                                                           has_page ? static_cast<uint16_t>(page) : 0;
                                                       ctx->device.name = name_text;
                                                       EndDialog(dlg, IDOK);
                                                       return TRUE;
                                                   }
                                                   case WM_CLOSE:
                                                       EndDialog(dlg, IDCANCEL);
                                                       return TRUE;
                                                   default:
                                                       return FALSE;
                                               }
                                           },
                                           reinterpret_cast<LPARAM>(&ctx));

    if (result != IDOK) return false;
    inout = ctx.device;
    return true;
}

INT_PTR CALLBACK OptionsProc(HWND dlg, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_INITDIALOG: {
            auto* ctx = reinterpret_cast<OptionsCtx*>(lparam);
            SetWindowLongPtrW(dlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));

            SetDlgItemInt(dlg, IDC_INTERVAL, ctx->settings.refresh_secs, FALSE);
            HWND spin = GetDlgItem(dlg, IDC_SPIN);
            SendMessageW(spin, UDM_SETBUDDY, reinterpret_cast<WPARAM>(GetDlgItem(dlg, IDC_INTERVAL)), 0);
            SendMessageW(spin, UDM_SETRANGE32, 5, 3600);
            SendMessageW(spin, UDM_SETPOS32, 0, static_cast<LPARAM>(ctx->settings.refresh_secs));

            CheckDlgButton(dlg, IDC_DEMO, ctx->settings.demo ? BST_CHECKED : BST_UNCHECKED);
            FillList(dlg, ctx);
            UpdateButtons(dlg);
            UpdateStatus(dlg);
            SetTimer(dlg, kStatusTimer, 600, nullptr);
            SetFocus(GetDlgItem(dlg, IDC_INTERVAL));
            return FALSE;
        }

        case WM_TIMER:
            if (wparam == kStatusTimer) {
                UpdateStatus(dlg);
                return TRUE;
            }
            return FALSE;

        case WM_COMMAND: {
            auto* ctx = options_ctx(dlg);
            switch (LOWORD(wparam)) {
                case IDOK: {
                    BOOL error = FALSE;
                    const LRESULT position =
                        SendDlgItemMessageW(dlg, IDC_SPIN, UDM_GETPOS32, 0,
                                            reinterpret_cast<LPARAM>(&error));
                    unsigned secs = error ? ctx->settings.refresh_secs
                                          : static_cast<unsigned>(position);
                    secs = (std::min)((std::max)(secs, 5u), 3600u);
                    ctx->settings.refresh_secs = secs;
                    ctx->settings.demo = IsDlgButtonChecked(dlg, IDC_DEMO) == BST_CHECKED;
                    EndDialog(dlg, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    EndDialog(dlg, IDCANCEL);
                    return TRUE;

                case IDC_ADD: {
                    hid::ExtraDevice device;
                    if (EditDevice(dlg, device, true)) {
                        ctx->settings.extra.push_back(device);
                        FillList(dlg, ctx);
                        const LRESULT count =
                            SendDlgItemMessageW(dlg, IDC_DEVICES, LB_GETCOUNT, 0, 0);
                        SendDlgItemMessageW(dlg, IDC_DEVICES, LB_SETCURSEL, count - 1, 0);
                        UpdateButtons(dlg);
                    }
                    return TRUE;
                }

                case IDC_EDIT: {
                    const int index = SelectedIndex(dlg);
                    if (index < 0 || static_cast<size_t>(index) >= ctx->settings.extra.size())
                        return TRUE;
                    hid::ExtraDevice device = ctx->settings.extra[static_cast<size_t>(index)];
                    if (EditDevice(dlg, device, false)) {
                        ctx->settings.extra[static_cast<size_t>(index)] = device;
                        FillList(dlg, ctx);
                        SendDlgItemMessageW(dlg, IDC_DEVICES, LB_SETCURSEL, index, 0);
                        UpdateButtons(dlg);
                    }
                    return TRUE;
                }

                case IDC_DEL: {
                    const int index = SelectedIndex(dlg);
                    if (index < 0 || static_cast<size_t>(index) >= ctx->settings.extra.size())
                        return TRUE;
                    ctx->settings.extra.erase(ctx->settings.extra.begin() + index);
                    FillList(dlg, ctx);
                    UpdateButtons(dlg);
                    return TRUE;
                }

                case IDC_REFRESH:
                    RequestRefresh();
                    UpdateStatus(dlg);
                    return TRUE;

                case IDC_DEVICES:
                    if (HIWORD(wparam) == LBN_SELCHANGE) {
                        UpdateButtons(dlg);
                    } else if (HIWORD(wparam) == LBN_DBLCLK) {
                        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_EDIT, BN_CLICKED), 0);
                    }
                    return TRUE;

                default:
                    return FALSE;
            }
        }

        case WM_CLOSE:
            EndDialog(dlg, IDCANCEL);
            return TRUE;

        case WM_DESTROY:
            KillTimer(dlg, kStatusTimer);
            return FALSE;

        default:
            return FALSE;
    }
}

}  // namespace

bool ShowSettingsDialog(HWND parent, Settings& settings) {
    OptionsCtx ctx;
    ctx.settings = settings;

    const INT_PTR result =
        DialogBoxParamW(PluginModule(), MAKEINTRESOURCEW(IDD_OPTIONS), parent, OptionsProc,
                        reinterpret_cast<LPARAM>(&ctx));
    if (result == -1) {
        return false;  // 对话框创建失败（资源缺失等），保持原设置
    }
    if (result != IDOK) return false;

    settings = ctx.settings;
    return true;
}
