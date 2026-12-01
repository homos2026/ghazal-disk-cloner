#ifdef _WIN32
#include "win32/win_common.h"
#include "ui/main_window.h"
#include "win32/disk_enum.h"
#include "win32/pipeline_engine.h"
#include "win32/rescue_usb.h"
#include "win32/telegram_notify.h"

#include <commctrl.h>
#include <commdlg.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ghazal {
namespace {

constexpr int IDI_APP_ICON = 101;

// Message IDs from background worker -> UI thread
constexpr UINT WM_APP_PROGRESS = WM_APP + 101;
constexpr UINT WM_APP_LOG = WM_APP + 102;
constexpr UINT WM_APP_DONE = WM_APP + 103;
constexpr UINT WM_APP_DISKS_REFRESH = WM_APP + 104;

// Control IDs
enum CtrlId : int {
    IDC_NAV_BACKUP = 1001,
    IDC_NAV_RESTORE = 1002,
    IDC_NAV_CLONE = 1003,
    IDC_NAV_VHD = 1004,
    IDC_NAV_USB = 1005,
    IDC_BTN_REFRESH = 1006,

    // Shared / Action panel
    IDC_SRC_DISK_COMBO = 1101,
    IDC_DST_DISK_COMBO = 1102,
    IDC_FILE_EDIT = 1103,
    IDC_FILE_BROWSE = 1104,
    IDC_PASS_EDIT = 1105,
    IDC_COMP_COMBO = 1106,
    IDC_CHK_RAW = 1107,
    IDC_CHK_VERIFY = 1108,
    IDC_CHK_RESIZE = 1109,
    IDC_CHK_BOOTFIX = 1110,
    IDC_CHK_TG = 1111,
    IDC_TG_TOKEN_EDIT = 1112,
    IDC_TG_CHAT_EDIT = 1113,
    IDC_WIM_EDIT = 1114,
    IDC_WIM_BROWSE = 1115,
    IDC_BTN_INSPECT = 1116,
    IDC_BTN_ACTION = 1117,
    IDC_BTN_CANCEL = 1118,
    IDC_PROGRESS_BAR = 1119,
    IDC_LOG_EDIT = 1120,
    IDC_DISK_LISTBOX = 1121,
    IDC_IMG_INFO_LABEL = 1122,
    IDC_STATUS_LABEL = 1123,
    IDC_VHD_EDIT = 1124,
    IDC_VHD_BROWSE = 1125,
    IDC_VHD_MODE_COMBO = 1126,
};

// GHAZAL AUTO Dark Carbon + Gold + Cyan Palette
constexpr COLORREF kBgMain = RGB(14, 18, 25);
constexpr COLORREF kBgPanel = RGB(22, 28, 38);
constexpr COLORREF kBgInput = RGB(30, 38, 52);
constexpr COLORREF kBgSidebar = RGB(11, 14, 20);
constexpr COLORREF kGold = RGB(245, 166, 35);
constexpr COLORREF kCyan = RGB(0, 212, 255);
constexpr COLORREF kGreen = RGB(16, 185, 129);
constexpr COLORREF kRed = RGB(239, 68, 68);
constexpr COLORREF kTextPrimary = RGB(241, 245, 249);
constexpr COLORREF kTextMuted = RGB(148, 163, 184);
constexpr COLORREF kBorder = RGB(45, 56, 75);

enum TabMode { kTabBackup = 0, kTabRestore = 1, kTabClone = 2, kTabVhd = 3, kTabUsb = 4 };

struct AppState {
    HWND hwnd = nullptr;
    HINSTANCE hInst = nullptr;
    ULONG_PTR gdip_token = 0;
    HFONT font_title = nullptr;
    HFONT font_ui = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_mono = nullptr;

    HBRUSH br_main = nullptr;
    HBRUSH br_panel = nullptr;
    HBRUSH br_input = nullptr;
    HBRUSH br_sidebar = nullptr;

    TabMode active_tab = kTabBackup;
    std::vector<WinDiskInfo> disks;
    bool has_inspected_img = false;
    GzFileHeader inspected_hdr{};
    GzDiskMeta inspected_meta{};

    std::atomic<bool> busy{false};
    std::atomic<bool> cancel_flag{false};
    std::thread worker;

    // Live UI metric cache
    LiveProgress last_prog{};
    std::vector<HWND> label_hw;

    // Controls
    HWND nav_btns[5]{};
    HWND btn_refresh{};
    HWND disk_listbox{};
    HWND lbl_src{}, combo_src{};
    HWND lbl_dst{}, combo_dst{};
    HWND lbl_file{}, edit_file{}, btn_file{}, btn_inspect{};
    HWND lbl_wim{}, edit_wim{}, btn_wim{};
    HWND lbl_vhd{}, edit_vhd{}, btn_vhd{}, lbl_vhd_mode{}, combo_vhd_mode{};
    HWND lbl_pass{}, edit_pass{};
    HWND lbl_comp{}, combo_comp{};
    HWND chk_raw{}, chk_verify{}, chk_resize{}, chk_bootfix{}, chk_tg{};
    HWND lbl_tg_tok{}, edit_tg_tok{}, lbl_tg_chat{}, edit_tg_chat{};
    HWND lbl_img_info{};
    HWND btn_action{}, btn_cancel{};
    HWND prog_bar{}, lbl_status{};
    HWND edit_log{};
};

AppState* get_state(HWND hwnd) {
    return reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

void enable_dark_title_bar(HWND hwnd) {
    HMODULE hDwm = LoadLibraryW(L"dwmapi.dll");
    if (!hDwm) return;
    using PfnDwmSet = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto fn = reinterpret_cast<PfnDwmSet>(GetProcAddress(hDwm, "DwmSetWindowAttribute"));
    if (fn) {
        BOOL dark = TRUE;
        fn(hwnd, 20, &dark, sizeof(dark));  // Win10 2004+ / Win11
        fn(hwnd, 19, &dark, sizeof(dark));  // Win10 1809..1909 fallback
    }
    FreeLibrary(hDwm);
}

std::wstring get_ctrl_text(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    s.resize(static_cast<size_t>(len));
    return s;
}

std::wstring ini_path_w() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p(exe);
    auto slash = p.find_last_of(L"\\/");
    std::wstring dir = (slash == std::wstring::npos) ? L"." : p.substr(0, slash);
    return dir + L"\\GhazalCloner.ini";
}

void load_telegram_ini(AppState* st) {
    wchar_t tok[256]{}, chat[128]{};
    auto ini = ini_path_w();
    GetPrivateProfileStringW(L"Telegram", L"BotToken", L"", tok, 256, ini.c_str());
    GetPrivateProfileStringW(L"Telegram", L"ChatId", L"", chat, 128, ini.c_str());
    SetWindowTextW(st->edit_tg_tok, tok);
    SetWindowTextW(st->edit_tg_chat, chat);
    if (tok[0] != L'\0' && chat[0] != L'\0') {
        SendMessageW(st->chk_tg, BM_SETCHECK, BST_CHECKED, 0);
    }
}

void save_telegram_ini(AppState* st) {
    auto ini = ini_path_w();
    WritePrivateProfileStringW(L"Telegram", L"BotToken", get_ctrl_text(st->edit_tg_tok).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Telegram", L"ChatId", get_ctrl_text(st->edit_tg_chat).c_str(), ini.c_str());
}

void append_log(AppState* st, const std::string& line) {
    SYSTEMTIME tm{};
    GetLocalTime(&tm);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "[%02d:%02d:%02d] ", tm.wHour, tm.wMinute, tm.wSecond);
    std::wstring wline = to_wide(std::string(ts) + line + "\r\n");

    int len = GetWindowTextLengthW(st->edit_log);
    SendMessageW(st->edit_log, EM_SETSEL, len, len);
    SendMessageW(st->edit_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(wline.c_str()));
    SendMessageW(st->edit_log, EM_SCROLLCARET, 0, 0);
}

void post_log(HWND hwnd, const std::string& line) {
    auto* msg = new std::string(line);
    if (!PostMessageW(hwnd, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(msg))) delete msg;
}

void post_progress(HWND hwnd, const LiveProgress& lp) {
    auto* copy = new LiveProgress(lp);
    if (!PostMessageW(hwnd, WM_APP_PROGRESS, 0, reinterpret_cast<LPARAM>(copy))) delete copy;
}

void post_done(HWND hwnd, bool ok, const std::string& msg) {
    auto* copy = new std::string(msg);
    if (!PostMessageW(hwnd, WM_APP_DONE, ok ? 1 : 0, reinterpret_cast<LPARAM>(copy))) delete copy;
}

std::string disk_summary_line(const WinDiskInfo& d) {
    std::ostringstream ss;
    ss << "Disk " << d.disk_index << " | " << d.model << " | "
       << format_bytes(d.size_bytes) << " | " << d.bus_type_name << " | "
       << (d.style == kPartStyleGpt ? "GPT/UEFI" : (d.style == kPartStyleMbr ? "MBR/Legacy" : "RAW"));
    if (d.is_boot_os_disk) ss << " [LIVE OS]";
    else if (d.is_removable || d.bus_type_name == "USB") ss << " [USB]";
    return ss.str();
}

void populate_disk_lists(AppState* st) {
    st->disks.clear();
    enumerate_physical_disks(st->disks);

    SendMessageW(st->disk_listbox, LB_RESETCONTENT, 0, 0);
    SendMessageW(st->combo_src, CB_RESETCONTENT, 0, 0);
    SendMessageW(st->combo_dst, CB_RESETCONTENT, 0, 0);

    for (size_t i = 0; i < st->disks.size(); ++i) {
        const auto& d = st->disks[i];
        std::wstring ws = to_wide(disk_summary_line(d));
        int lb_idx = static_cast<int>(SendMessageW(st->disk_listbox, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(ws.c_str())));
        SendMessageW(st->disk_listbox, LB_SETITEMDATA, lb_idx, static_cast<LPARAM>(d.disk_index));

        int s_idx = static_cast<int>(SendMessageW(st->combo_src, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(ws.c_str())));
        SendMessageW(st->combo_src, CB_SETITEMDATA, s_idx, static_cast<LPARAM>(d.disk_index));

        int d_idx = static_cast<int>(SendMessageW(st->combo_dst, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(ws.c_str())));
        SendMessageW(st->combo_dst, CB_SETITEMDATA, d_idx, static_cast<LPARAM>(d.disk_index));
    }

    if (!st->disks.empty()) {
        SendMessageW(st->combo_src, CB_SETCURSEL, 0, 0);
        size_t def_dst = st->disks.size() > 1 ? 1 : 0;
        SendMessageW(st->combo_dst, CB_SETCURSEL, def_dst, 0);
    }
}

void update_tab_visibility(AppState* st) {
    const TabMode t = st->active_tab;
    auto show = [](HWND h, bool vis) { ShowWindow(h, vis ? SW_SHOW : SW_HIDE); };

    const bool is_bkp = (t == kTabBackup);
    const bool is_rst = (t == kTabRestore);
    const bool is_cln = (t == kTabClone);
    const bool is_vhd = (t == kTabVhd);
    const bool is_usb = (t == kTabUsb);
    const int vhd_mode = static_cast<int>(SendMessageW(st->combo_vhd_mode, CB_GETCURSEL, 0, 0));
    const bool vhd_to_img = is_vhd && (vhd_mode <= 0);
    const bool vhd_to_disk = is_vhd && (vhd_mode == 1);

    show(st->lbl_src, is_bkp || is_cln);
    show(st->combo_src, is_bkp || is_cln);

    show(st->lbl_vhd, is_vhd);
    show(st->edit_vhd, is_vhd);
    show(st->btn_vhd, is_vhd);
    show(st->lbl_vhd_mode, is_vhd);
    show(st->combo_vhd_mode, is_vhd);

    show(st->lbl_dst, is_rst || is_cln || is_usb || vhd_to_disk);
    show(st->combo_dst, is_rst || is_cln || is_usb || vhd_to_disk);
    SetWindowTextW(st->lbl_dst, is_usb ? L"Target USB Drive (يُفرمت بالكامل):"
                                       : L"Target Disk (الهارد الهدف - سيتم مسحه):");

    show(st->lbl_file, is_bkp || is_rst || vhd_to_img);
    show(st->edit_file, is_bkp || is_rst || vhd_to_img);
    show(st->btn_file, is_bkp || is_rst || vhd_to_img);
    show(st->btn_inspect, is_rst);
    SetWindowTextW(st->lbl_file, (is_bkp || vhd_to_img) ? L"Output Image (.gzimg):" : L"Backup Image (.gzimg):");

    show(st->lbl_wim, is_usb);
    show(st->edit_wim, is_usb);
    show(st->btn_wim, is_usb);

    show(st->lbl_pass, is_bkp || is_rst || vhd_to_img);
    show(st->edit_pass, is_bkp || is_rst || vhd_to_img);

    show(st->lbl_comp, is_bkp || vhd_to_img);
    show(st->combo_comp, is_bkp || vhd_to_img);

    show(st->chk_raw, is_bkp || is_cln || vhd_to_img);
    show(st->chk_verify, is_bkp || vhd_to_img);
    show(st->chk_resize, is_rst || is_cln || vhd_to_disk);
    show(st->chk_bootfix, is_rst || is_cln || vhd_to_disk);
    show(st->lbl_img_info, is_rst);

    const wchar_t* cta = L"START BACKUP (.GZIMG)";
    if (is_rst) cta = L"RESTORE IMAGE TO DISK";
    else if (is_cln) cta = L"CLONE DISK DIRECTLY";
    else if (vhd_to_img) cta = L"CONVERT .VHD/.VHDX -> .GZIMG";
    else if (vhd_to_disk) cta = L"CLONE .VHD/.VHDX -> TARGET DISK";
    else if (is_usb) cta = L"CREATE DUAL-BOOT RESCUE USB";
    SetWindowTextW(st->btn_action, cta);

    InvalidateRect(st->hwnd, nullptr, TRUE);
}

void set_busy_ui(AppState* st, bool busy) {
    st->busy.store(busy);
    EnableWindow(st->btn_action, !busy);
    EnableWindow(st->btn_refresh, !busy);
    EnableWindow(st->btn_cancel, busy);
    for (int i = 0; i < 5; ++i) EnableWindow(st->nav_btns[i], !busy);
}

void draw_partition_bar(Gdiplus::Graphics& g, const WinDiskInfo& d, int x, int y, int w, int h) {
    Gdiplus::SolidBrush bg(Gdiplus::Color(255, 28, 35, 48));
    g.FillRectangle(&bg, x, y, w, h);

    if (d.size_bytes == 0) return;
    int cur_x = x;
    for (const auto& p : d.partitions) {
        int pw = std::max(8, static_cast<int>((static_cast<double>(p.size_bytes) / d.size_bytes) * w));
        if (cur_x + pw > x + w) pw = (x + w) - cur_x;
        if (pw <= 1) continue;

        Gdiplus::Color col(255, 16, 185, 129);  // Data Emerald
        if (p.role == kRoleEfi || p.role == kRoleSystemReserved) col = Gdiplus::Color(255, 0, 212, 255);
        else if (p.role == kRoleMsr) col = Gdiplus::Color(255, 100, 116, 139);
        else if (p.role == kRoleWindowsOs) col = Gdiplus::Color(255, 245, 166, 35);
        else if (p.role == kRoleRecovery) col = Gdiplus::Color(255, 168, 85, 247);

        Gdiplus::SolidBrush pb(col);
        g.FillRectangle(&pb, cur_x + 1, y + 1, pw - 2, h - 2);
        cur_x += pw;
    }
    Gdiplus::Pen border(Gdiplus::Color(255, 55, 70, 95), 1.0f);
    g.DrawRectangle(&border, x, y, w, h);
}

void paint_window_chrome(AppState* st, HDC hdc, const RECT& rc) {
    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

    // Main background
    Gdiplus::SolidBrush bMain(Gdiplus::Color(255, 14, 18, 25));
    g.FillRectangle(&bMain, 0, 0, rc.right, rc.bottom);

    // Sidebar background
    Gdiplus::SolidBrush bSide(Gdiplus::Color(255, 11, 14, 20));
    g.FillRectangle(&bSide, 0, 0, 210, rc.bottom);

    // Top Header Bar
    Gdiplus::LinearGradientBrush bHdr(
        Gdiplus::Point(210, 0), Gdiplus::Point(rc.right, 68),
        Gdiplus::Color(255, 19, 25, 36), Gdiplus::Color(255, 15, 20, 28));
    g.FillRectangle(&bHdr, 210, 0, rc.right - 210, 68);

    // Divider lines
    Gdiplus::Pen pLine(Gdiplus::Color(255, 42, 52, 70), 1.0f);
    g.DrawLine(&pLine, 210, 0, 210, rc.bottom);
    g.DrawLine(&pLine, 210, 68, rc.right, 68);

    // Brand Title in Sidebar
    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::Font fBrand(&ff, 15, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fSub(&ff, 11, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::SolidBrush bGold(Gdiplus::Color(255, 245, 166, 35));
    Gdiplus::SolidBrush bCyan(Gdiplus::Color(255, 0, 212, 255));
    Gdiplus::SolidBrush bWhite(Gdiplus::Color(255, 241, 245, 249));
    Gdiplus::SolidBrush bMuted(Gdiplus::Color(255, 148, 163, 184));

    g.DrawString(L"GHAZAL AUTO", -1, &fBrand, Gdiplus::PointF(18, 16), &bGold);
    g.DrawString(L"DISK CLONER PRO", -1, &fSub, Gdiplus::PointF(18, 38), &bCyan);

    // Header Subtitle / Environment Badge
    const wchar_t* tab_titles[] = {
        L"BACKUP DISK TO .GZIMG (LIVE VSS + ZSTD + AES-256)",
        L"RESTORE .GZIMG IMAGE TO DISK (LEGACY MBR & UEFI GPT)",
        L"DIRECT HIGH-SPEED DISK-TO-DISK CLONE",
        L"IMPORT .VHD / .VHDX VIRTUAL DISK (ACRONIS / MACRIUM MIGRATION)",
        L"DUAL-BOOT RESCUE USB BUILDER (LEGACY BIOS + UEFI x64)",
    };
    Gdiplus::Font fHdr(&ff, 15, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    g.DrawString(tab_titles[st->active_tab], -1, &fHdr, Gdiplus::PointF(230, 14), &bWhite);

    std::wstring env_str = is_running_in_winpe()
                               ? L"MODE: WinPE Offline Rescue (Direct Hardware I/O Active)"
                               : (is_process_elevated()
                                      ? L"MODE: Live Windows Administrator (VSS Snapshot + Smart Bitmap Ready)"
                                      : L"WARNING: Run as Administrator for Raw Disk & VSS Access!");
    g.DrawString(env_str.c_str(), -1, &fSub, Gdiplus::PointF(230, 38),
                 is_process_elevated() ? &bMuted : &bGold);

    // Visual Partition Bar for currently selected disk in Listbox
    int sel = static_cast<int>(SendMessageW(st->disk_listbox, LB_GETCURSEL, 0, 0));
    if (sel >= 0 && sel < static_cast<int>(st->disks.size())) {
        const auto& d = st->disks[static_cast<size_t>(sel)];
        const int bar_x = 230, bar_y = 195, bar_w = std::max(200, static_cast<int>(rc.right - 250));
        draw_partition_bar(g, d, bar_x, bar_y, bar_w, 16);

        std::ostringstream leg;
        leg << "Disk " << d.disk_index << ": ";
        for (const auto& p : d.partitions) {
            std::string rname = "Data";
            if (p.role == kRoleEfi) rname = "EFI";
            else if (p.role == kRoleMsr) rname = "MSR";
            else if (p.role == kRoleSystemReserved) rname = "SysRes";
            else if (p.role == kRoleWindowsOs) rname = "Windows";
            else if (p.role == kRoleRecovery) rname = "WinRE";
            leg << "[" << rname << " " << format_bytes(p.size_bytes) << (p.letter.empty() ? "" : " " + p.letter + ":") << "] ";
        }
        std::wstring wleg = to_wide(leg.str());
        g.DrawString(wleg.c_str(), -1, &fSub, Gdiplus::PointF(static_cast<float>(bar_x), 215.0f), &bMuted);
    }
}

void paint_owner_button(const DRAWITEMSTRUCT* dis, const AppState* st) {
    HDC hdc = dis->hDC;
    RECT r = dis->rcItem;
    bool hover_or_focus = (dis->itemState & ODS_SELECTED) != 0;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;

    COLORREF bg = kBgPanel;
    COLORREF txt = kTextPrimary;
    COLORREF border = kBorder;

    if (dis->CtlID >= IDC_NAV_BACKUP && dis->CtlID <= IDC_NAV_USB) {
        bool active = (static_cast<int>(dis->CtlID) - IDC_NAV_BACKUP) == static_cast<int>(st->active_tab);
        bg = active ? RGB(28, 38, 56) : kBgSidebar;
        txt = active ? kGold : kTextMuted;
        border = active ? kGold : kBgSidebar;
    } else if (dis->CtlID == IDC_BTN_ACTION) {
        bg = disabled ? RGB(50, 58, 70) : (hover_or_focus ? RGB(215, 140, 20) : kGold);
        txt = disabled ? kTextMuted : RGB(12, 16, 22);
        border = bg;
    } else if (dis->CtlID == IDC_BTN_CANCEL) {
        bg = disabled ? RGB(40, 44, 52) : kRed;
        txt = disabled ? kTextMuted : kTextPrimary;
        border = bg;
    } else {
        bg = hover_or_focus ? RGB(42, 54, 74) : RGB(30, 39, 54);
        txt = kCyan;
        border = kBorder;
    }

    HBRUSH hbr = CreateSolidBrush(bg);
    FillRect(hdc, &r, hbr);
    DeleteObject(hbr);

    HPEN hpen = CreatePen(PS_SOLID, 1, border);
    HPEN old_p = reinterpret_cast<HPEN>(SelectObject(hdc, hpen));
    HBRUSH old_b = reinterpret_cast<HBRUSH>(SelectObject(hdc, GetStockObject(NULL_BRUSH)));
    Rectangle(hdc, r.left, r.top, r.right, r.bottom);
    SelectObject(hdc, old_b);
    SelectObject(hdc, old_p);
    DeleteObject(hpen);

    wchar_t text[128]{};
    GetWindowTextW(dis->hwndItem, text, 128);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, txt);
    HFONT old_f = reinterpret_cast<HFONT>(SelectObject(hdc, st->font_bold));
    RECT tr = r;
    DrawTextW(hdc, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, old_f);
}

void browse_save_gzimg(AppState* st) {
    wchar_t file[MAX_PATH] = L"GhazalAuto_Backup.gzimg";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = st->hwnd;
    ofn.lpstrFilter = L"Ghazal Disk Image (*.gzimg)\0*.gzimg\0All Files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"gzimg";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (GetSaveFileNameW(&ofn)) SetWindowTextW(st->edit_file, file);
}

void browse_open_gzimg(AppState* st) {
    wchar_t file[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = st->hwnd;
    ofn.lpstrFilter = L"Ghazal Disk Image (*.gzimg)\0*.gzimg\0All Files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) SetWindowTextW(st->edit_file, file);
}

void browse_open_wim(AppState* st) {
    wchar_t file[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = st->hwnd;
    ofn.lpstrFilter = L"Windows Imaging (*.wim)\0*.wim\0All Files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) SetWindowTextW(st->edit_wim, file);
}

void browse_open_vhd(AppState* st) {
    wchar_t file[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = st->hwnd;
    ofn.lpstrFilter = L"Virtual Hard Disk (*.vhd;*.vhdx)\0*.vhd;*.vhdx\0All Files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) SetWindowTextW(st->edit_vhd, file);
}

void do_inspect_image(AppState* st) {
    std::wstring path = get_ctrl_text(st->edit_file);
    if (path.empty()) {
        MessageBoxW(st->hwnd, L"Select a .gzimg file first.", L"GHAZAL AUTO", MB_ICONINFORMATION);
        return;
    }
    GzFileHeader hdr{};
    GzDiskMeta meta{};
    std::string err;
    if (!inspect_gzimg_file(path, hdr, meta, err)) {
        st->has_inspected_img = false;
        SetWindowTextW(st->lbl_img_info, to_wide("Inspect error: " + err).c_str());
        return;
    }
    st->has_inspected_img = true;
    st->inspected_hdr = hdr;
    st->inspected_meta = meta;
    std::ostringstream ss;
    ss << "Model: " << meta.disk_model
       << " | Orig Size: " << format_bytes(meta.source_disk_bytes)
       << " | Style: " << (meta.style == kPartStyleGpt ? "UEFI/GPT" : "Legacy/MBR")
       << " | Partitions: " << meta.partitions.size()
       << ((hdr.flags & kFlagEncrypted) ? " | [ENCRYPTED AES-256]" : " | [PLAIN]");
    SetWindowTextW(st->lbl_img_info, to_wide(ss.str()).c_str());
    append_log(st, "Inspected image: " + ss.str());
}

uint32_t combo_selected_disk(HWND combo, uint32_t fallback = 0) {
    int sel = static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0));
    if (sel < 0) return fallback;
    return static_cast<uint32_t>(SendMessageW(combo, CB_GETITEMDATA, sel, 0));
}

GzCompression combo_selected_comp(HWND combo) {
    int sel = static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0));
    if (sel < 0) return kCompressZstdBal;
    return static_cast<GzCompression>(SendMessageW(combo, CB_GETITEMDATA, sel, 0));
}

bool is_path_on_disk(const std::wstring& path, const WinDiskInfo* d) {
    if (!d || path.size() < 2 || path[1] != L':') return false;
    char ltr = static_cast<char>(toupper(static_cast<unsigned char>(path[0])));
    for (const auto& p : d->partitions) {
        if (!p.letter.empty() && static_cast<char>(toupper(static_cast<unsigned char>(p.letter[0]))) == ltr) {
            return true;
        }
    }
    return false;
}

void start_active_operation(AppState* st) {
    if (st->busy.load()) return;
    if (st->worker.joinable()) st->worker.join();
    st->cancel_flag.store(false);
    save_telegram_ini(st);

    const bool tg_on = (SendMessageW(st->chk_tg, BM_GETCHECK, 0, 0) == BST_CHECKED);
    const std::string tg_tok = to_utf8(get_ctrl_text(st->edit_tg_tok));
    const std::string tg_chat = to_utf8(get_ctrl_text(st->edit_tg_chat));

    auto notify_tg = [tg_on, tg_tok, tg_chat](const std::string& m) {
        if (tg_on && !tg_tok.empty() && !tg_chat.empty()) {
            send_telegram_message(tg_tok, tg_chat, m);
        }
    };

    HWND hwnd = st->hwnd;
    SendMessageW(st->prog_bar, PBM_SETPOS, 0, 0);

    if (st->active_tab == kTabBackup) {
        BackupOptions opts;
        opts.source_disk_index = combo_selected_disk(st->combo_src);
        opts.output_file = get_ctrl_text(st->edit_file);
        if (opts.output_file.empty()) {
            MessageBoxW(hwnd, L"Choose an output .gzimg file path.", L"GHAZAL AUTO", MB_ICONWARNING);
            return;
        }
        opts.compression = combo_selected_comp(st->combo_comp);
        opts.password = to_utf8(get_ctrl_text(st->edit_pass));
        opts.raw_sector_mode = (SendMessageW(st->chk_raw, BM_GETCHECK, 0, 0) == BST_CHECKED);
        opts.verify_after_backup = (SendMessageW(st->chk_verify, BM_GETCHECK, 0, 0) == BST_CHECKED);

        for (const auto& d : st->disks) {
            if (d.disk_index == opts.source_disk_index && is_path_on_disk(opts.output_file, &d)) {
                append_log(st, "WARNING: Output path is on the SAME physical disk as Source Disk!");
                if (MessageBoxW(
                        hwnd,
                        L"تنبيه مهم للسرعة:\nملف الباك اب محفوظ حالياً على نفس الهارد المصدر (مثلاً C: على Disk 0)!\n"
                        L"ده بيبطأ السرعة 3 أضعاف بسبب القراءة والكتابة و VSS على نفس الهارد.\n\n"
                        L"يُفضّل اختيار هارد ثاني (مثل Disk 1 أو Disk 2) من زر Browse.\n"
                        L"هل تريد الاستمرار على نفس الهارد على أي حال؟",
                        L"GHAZAL AUTO - Same Disk Warning",
                        MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
                    return;
                }
                break;
            }
        }

        set_busy_ui(st, true);
        append_log(st, "Starting Backup of Disk " + std::to_string(opts.source_disk_index) + "...");
        st->worker = std::thread([st, opts, hwnd, notify_tg]() {
            std::string err;
            bool ok = backup_disk_to_gzimg(
                opts, st->cancel_flag,
                [hwnd](const LiveProgress& lp) { post_progress(hwnd, lp); },
                [hwnd](const std::string& l) { post_log(hwnd, l); },
                err);
            std::string summary = ok ? "GHAZAL AUTO Cloner: Disk Backup completed successfully!"
                                     : ("Backup failed: " + err);
            notify_tg(summary);
            post_done(hwnd, ok, summary);
        });
    } else if (st->active_tab == kTabRestore) {
        RestoreOptions opts;
        opts.input_file = get_ctrl_text(st->edit_file);
        opts.target_disk_index = combo_selected_disk(st->combo_dst);
        opts.password = to_utf8(get_ctrl_text(st->edit_pass));
        opts.auto_resize_os = (SendMessageW(st->chk_resize, BM_GETCHECK, 0, 0) == BST_CHECKED);
        opts.repair_boot = (SendMessageW(st->chk_bootfix, BM_GETCHECK, 0, 0) == BST_CHECKED);
        if (opts.input_file.empty()) {
            MessageBoxW(hwnd, L"Choose a .gzimg backup file.", L"GHAZAL AUTO", MB_ICONWARNING);
            return;
        }
        std::wstring warn = L"WARNING: ALL DATA ON DISK " + std::to_wstring(opts.target_disk_index) +
                            L" WILL BE PERMANENTLY ERASED AND REPLACED!\n\nContinue Restore?";
        if (MessageBoxW(hwnd, warn.c_str(), L"Confirm Disk Overwrite",
                        MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        set_busy_ui(st, true);
        append_log(st, "Starting Restore to Disk " + std::to_string(opts.target_disk_index) + "...");
        st->worker = std::thread([st, opts, hwnd, notify_tg]() {
            std::string err;
            bool ok = restore_gzimg_to_disk(
                opts, st->cancel_flag,
                [hwnd](const LiveProgress& lp) { post_progress(hwnd, lp); },
                [hwnd](const std::string& l) { post_log(hwnd, l); },
                err);
            std::string summary = ok ? "GHAZAL AUTO Cloner: Disk Restore completed successfully!"
                                     : ("Restore failed: " + err);
            notify_tg(summary);
            post_done(hwnd, ok, summary);
        });
    } else if (st->active_tab == kTabClone) {
        CloneOptions opts;
        opts.source_disk_index = combo_selected_disk(st->combo_src);
        opts.target_disk_index = combo_selected_disk(st->combo_dst);
        opts.raw_sector_mode = (SendMessageW(st->chk_raw, BM_GETCHECK, 0, 0) == BST_CHECKED);
        opts.auto_resize_os = (SendMessageW(st->chk_resize, BM_GETCHECK, 0, 0) == BST_CHECKED);
        opts.repair_boot = (SendMessageW(st->chk_bootfix, BM_GETCHECK, 0, 0) == BST_CHECKED);
        if (opts.source_disk_index == opts.target_disk_index) {
            MessageBoxW(hwnd, L"Source and Target disk must be different!", L"GHAZAL AUTO", MB_ICONERROR);
            return;
        }
        std::wstring warn = L"WARNING: ALL DATA ON TARGET DISK " + std::to_wstring(opts.target_disk_index) +
                            L" WILL BE ERASED!\n\nClone Disk " + std::to_wstring(opts.source_disk_index) +
                            L" -> Disk " + std::to_wstring(opts.target_disk_index) + L"?";
        if (MessageBoxW(hwnd, warn.c_str(), L"Confirm Disk Clone",
                        MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        set_busy_ui(st, true);
        st->worker = std::thread([st, opts, hwnd, notify_tg]() {
            std::string err;
            bool ok = clone_disk_to_disk(
                opts, st->cancel_flag,
                [hwnd](const LiveProgress& lp) { post_progress(hwnd, lp); },
                [hwnd](const std::string& l) { post_log(hwnd, l); },
                err);
            std::string summary = ok ? "GHAZAL AUTO Cloner: Direct Disk Clone completed!"
                                     : ("Clone failed: " + err);
            notify_tg(summary);
            post_done(hwnd, ok, summary);
        });
    } else if (st->active_tab == kTabVhd) {
        std::wstring vhd_path = get_ctrl_text(st->edit_vhd);
        if (vhd_path.empty()) {
            MessageBoxW(hwnd, L"Choose a .vhd or .vhdx virtual disk file.", L"GHAZAL AUTO", MB_ICONWARNING);
            return;
        }
        int vhd_mode = static_cast<int>(SendMessageW(st->combo_vhd_mode, CB_GETCURSEL, 0, 0));
        if (vhd_mode <= 0) {
            BackupOptions opts;
            opts.output_file = get_ctrl_text(st->edit_file);
            if (opts.output_file.empty()) {
                MessageBoxW(hwnd, L"Choose an output .gzimg file path.", L"GHAZAL AUTO", MB_ICONWARNING);
                return;
            }
            opts.compression = combo_selected_comp(st->combo_comp);
            opts.password = to_utf8(get_ctrl_text(st->edit_pass));
            opts.raw_sector_mode = (SendMessageW(st->chk_raw, BM_GETCHECK, 0, 0) == BST_CHECKED);
            opts.verify_after_backup = (SendMessageW(st->chk_verify, BM_GETCHECK, 0, 0) == BST_CHECKED);

            set_busy_ui(st, true);
            append_log(st, "Converting VHD/VHDX to .gzimg...");
            st->worker = std::thread([st, vhd_path, opts, hwnd, notify_tg]() {
                std::string err;
                bool ok = convert_vhd_to_gzimg(
                    vhd_path, opts, st->cancel_flag,
                    [hwnd](const LiveProgress& lp) { post_progress(hwnd, lp); },
                    [hwnd](const std::string& l) { post_log(hwnd, l); },
                    err);
                std::string summary = ok ? "GHAZAL AUTO Cloner: VHD/VHDX converted to .gzimg successfully!"
                                         : ("VHD conversion failed: " + err);
                notify_tg(summary);
                post_done(hwnd, ok, summary);
            });
        } else {
            CloneOptions opts;
            opts.target_disk_index = combo_selected_disk(st->combo_dst);
            opts.auto_resize_os = (SendMessageW(st->chk_resize, BM_GETCHECK, 0, 0) == BST_CHECKED);
            opts.repair_boot = (SendMessageW(st->chk_bootfix, BM_GETCHECK, 0, 0) == BST_CHECKED);
            std::wstring warn = L"WARNING: ALL DATA ON DISK " + std::to_wstring(opts.target_disk_index) +
                                L" WILL BE ERASED!\n\nClone VHD/VHDX onto Disk " +
                                std::to_wstring(opts.target_disk_index) + L"?";
            if (MessageBoxW(hwnd, warn.c_str(), L"Confirm VHD Clone",
                            MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
                return;
            }
            set_busy_ui(st, true);
            append_log(st, "Cloning VHD/VHDX onto Disk " + std::to_string(opts.target_disk_index) + "...");
            st->worker = std::thread([st, vhd_path, opts, hwnd, notify_tg]() {
                std::string err;
                bool ok = clone_vhd_to_disk(
                    vhd_path, opts, st->cancel_flag,
                    [hwnd](const LiveProgress& lp) { post_progress(hwnd, lp); },
                    [hwnd](const std::string& l) { post_log(hwnd, l); },
                    err);
                std::string summary = ok ? "GHAZAL AUTO Cloner: VHD/VHDX cloned to SSD successfully!"
                                         : ("VHD clone failed: " + err);
                notify_tg(summary);
                post_done(hwnd, ok, summary);
            });
        }
    } else if (st->active_tab == kTabUsb) {
        RescueUsbOptions opts;
        opts.target_usb_disk_index = combo_selected_disk(st->combo_dst);
        opts.source_wim_path = get_ctrl_text(st->edit_wim);
        std::wstring warn = L"WARNING: USB DISK " + std::to_wstring(opts.target_usb_disk_index) +
                            L" WILL BE FORMATTED AS DUAL LEGACY/UEFI BOOT USB!\n\nContinue?";
        if (MessageBoxW(hwnd, warn.c_str(), L"Confirm Rescue USB Format",
                        MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        set_busy_ui(st, true);
        st->worker = std::thread([st, opts, hwnd]() {
            std::string err;
            bool ok = build_dual_rescue_usb(
                opts, st->cancel_flag,
                [hwnd](const std::string& l) { post_log(hwnd, l); },
                err);
            post_done(hwnd, ok, ok ? "Dual-Boot Rescue USB created successfully!" : ("USB Build failed: " + err));
        });
    }
}

void create_ui_controls(AppState* st, HWND hwnd) {
    HINSTANCE hi = st->hInst;
    auto mk_lbl = [&](const wchar_t* txt, int x, int y, int w, int h, int id = 0) {
        HWND c = CreateWindowExW(0, L"STATIC", txt, WS_CHILD | WS_VISIBLE | SS_LEFT,
                                 x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
        st->label_hw.push_back(c);
        return c;
    };
    auto mk_btn = [&](const wchar_t* txt, int x, int y, int w, int h, int id) {
        HWND c = CreateWindowExW(0, L"BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                 x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
        return c;
    };
    auto disable_visual_theme = [](HWND c) {
        if (HMODULE hUx = LoadLibraryW(L"uxtheme.dll")) {
            using PfnSetTheme = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
            if (auto pfn = reinterpret_cast<PfnSetTheme>(GetProcAddress(hUx, "SetWindowTheme"))) {
                pfn(c, L"", L"");
            }
            FreeLibrary(hUx);
        }
    };
    auto mk_chk = [&](const wchar_t* txt, int x, int y, int w, int h, int id, bool checked) {
        HWND c = CreateWindowExW(0, L"BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                 x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
        disable_visual_theme(c);
        if (checked) SendMessageW(c, BM_SETCHECK, BST_CHECKED, 0);
        return c;
    };

    // Sidebar Navigation
    st->nav_btns[0] = mk_btn(L"  Backup Image (.gzimg)", 14, 90, 182, 40, IDC_NAV_BACKUP);
    st->nav_btns[1] = mk_btn(L"  Restore Image", 14, 136, 182, 40, IDC_NAV_RESTORE);
    st->nav_btns[2] = mk_btn(L"  Direct Disk Clone", 14, 182, 182, 40, IDC_NAV_CLONE);
    st->nav_btns[3] = mk_btn(L"  Import VHD / VHDX", 14, 228, 182, 40, IDC_NAV_VHD);
    st->nav_btns[4] = mk_btn(L"  Rescue USB (WinPE)", 14, 274, 182, 40, IDC_NAV_USB);
    st->btn_refresh = mk_btn(L"Refresh Disks", 14, 336, 182, 34, IDC_BTN_REFRESH);

    // Physical Disks List
    mk_lbl(L"Detected Storage Drives (انقر لعرض تقسيم الهارد):", 230, 80, 400, 20);
    st->disk_listbox = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                       WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY,
                                       230, 102, 740, 86, hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DISK_LISTBOX)), hi, nullptr);
    SendMessageW(st->disk_listbox, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_mono), TRUE);

    // Form Controls (y = 246+)
    st->lbl_src = mk_lbl(L"Source Disk (الهارد المصدر):", 230, 246, 220, 20);
    st->combo_src = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                    455, 243, 515, 200, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SRC_DISK_COMBO)), hi, nullptr);
    SendMessageW(st->combo_src, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

    st->lbl_dst = mk_lbl(L"Target Disk:", 230, 280, 220, 20);
    st->combo_dst = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                    455, 277, 515, 200, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DST_DISK_COMBO)), hi, nullptr);
    SendMessageW(st->combo_dst, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

    st->lbl_file = mk_lbl(L"Image File (.gzimg):", 230, 314, 220, 20);
    st->edit_file = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                    455, 311, 355, 26, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FILE_EDIT)), hi, nullptr);
    SendMessageW(st->edit_file, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
    st->btn_file = mk_btn(L"Browse...", 818, 310, 74, 28, IDC_FILE_BROWSE);
    st->btn_inspect = mk_btn(L"Inspect", 896, 310, 74, 28, IDC_BTN_INSPECT);

    st->lbl_wim = mk_lbl(L"WinPE / WinRE WIM (اختياري):", 230, 314, 220, 20);
    st->edit_wim = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL,
                                   455, 311, 415, 26, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_WIM_EDIT)), hi, nullptr);
    SendMessageW(st->edit_wim, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
    st->btn_wim = mk_btn(L"Pick WIM", 878, 310, 92, 28, IDC_WIM_BROWSE);

    st->lbl_vhd = mk_lbl(L"Source .VHD / .VHDX File:", 230, 246, 220, 20);
    st->edit_vhd = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL,
                                   455, 243, 415, 26, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_VHD_EDIT)), hi, nullptr);
    SendMessageW(st->edit_vhd, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
    st->btn_vhd = mk_btn(L"Pick VHD", 878, 242, 92, 28, IDC_VHD_BROWSE);

    st->lbl_vhd_mode = mk_lbl(L"Import Mode:", 230, 382, 220, 20);
    st->combo_vhd_mode = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | CBS_DROPDOWNLIST,
                                         455, 378, 515, 120, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_VHD_MODE_COMBO)), hi, nullptr);
    SendMessageW(st->combo_vhd_mode, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
    SendMessageW(st->combo_vhd_mode, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Convert .VHD/.VHDX -> .GZIMG Image (تحويل لصيغة البرنامج)"));
    SendMessageW(st->combo_vhd_mode, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Clone .VHD/.VHDX -> Target Disk Directly (نسخ مباشر لهارد مع إصلاح البوت)"));
    SendMessageW(st->combo_vhd_mode, CB_SETCURSEL, 0, 0);

    st->lbl_pass = mk_lbl(L"Encryption Password (اختياري):", 230, 348, 220, 20);
    st->edit_pass = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL,
                                    455, 345, 220, 26, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PASS_EDIT)), hi, nullptr);
    SendMessageW(st->edit_pass, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

    st->lbl_comp = mk_lbl(L"Compression:", 690, 348, 95, 20);
    st->combo_comp = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                     788, 345, 182, 180, hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_COMP_COMBO)), hi, nullptr);
    SendMessageW(st->combo_comp, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
    auto add_comp = [&](const wchar_t* label, GzCompression val) {
        int idx = static_cast<int>(SendMessageW(st->combo_comp, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label)));
        SendMessageW(st->combo_comp, CB_SETITEMDATA, idx, static_cast<LPARAM>(val));
    };
    add_comp(L"None (Raw Max Speed)", kCompressNone);
    add_comp(L"Zstd Ultra-Fast (L-2)", kCompressZstdUltraFast);
    add_comp(L"Zstd Fast (L1 - Fastest)", kCompressZstdFast);
    add_comp(L"Zstd Compact (L5 - Small)", kCompressZstdBal);
    add_comp(L"Zstd Max Small (Level 9)", kCompressZstdMax);
    SendMessageW(st->combo_comp, CB_SETCURSEL, 2, 0);

    st->lbl_img_info = mk_lbl(L"Image Info: Click Inspect after choosing a .gzimg file.", 230, 382, 740, 22, IDC_IMG_INFO_LABEL);

    // Feature checkboxes (Verify unchecked by default so backup finishes immediately; can still check manually)
    st->chk_raw = mk_chk(L"Raw Sector-by-Sector (Bad Sector Skip)", 230, 410, 290, 22, IDC_CHK_RAW, false);
    st->chk_verify = mk_chk(L"Verify Integrity (SHA-256) After Backup (Slower)", 530, 410, 360, 22, IDC_CHK_VERIFY, false);
    st->chk_resize = mk_chk(L"Auto-Resize OS Partition (C:)", 230, 410, 250, 22, IDC_CHK_RESIZE, true);
    st->chk_bootfix = mk_chk(L"Auto-Fix Windows Boot (Legacy MBR & UEFI GPT)", 500, 410, 390, 22, IDC_CHK_BOOTFIX, true);

    // Optional Telegram notify row
    st->chk_tg = mk_chk(L"Telegram Notify:", 230, 442, 130, 22, IDC_CHK_TG, false);
    st->lbl_tg_tok = mk_lbl(L"Bot Token:", 365, 444, 70, 20);
    st->edit_tg_tok = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                      438, 440, 290, 24, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TG_TOKEN_EDIT)), hi, nullptr);
    SendMessageW(st->edit_tg_tok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
    st->lbl_tg_chat = mk_lbl(L"Chat ID:", 736, 444, 58, 20);
    st->edit_tg_chat = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                       798, 440, 172, 24, hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TG_CHAT_EDIT)), hi, nullptr);
    SendMessageW(st->edit_tg_chat, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

    // Action CTA + Cancel + Progress
    st->btn_action = mk_btn(L"START BACKUP (.GZIMG)", 230, 478, 280, 38, IDC_BTN_ACTION);
    st->btn_cancel = mk_btn(L"Cancel", 522, 478, 100, 38, IDC_BTN_CANCEL);
    EnableWindow(st->btn_cancel, FALSE);

    st->lbl_status = mk_lbl(L"Ready.", 636, 488, 334, 22, IDC_STATUS_LABEL);

    st->prog_bar = CreateWindowExW(0, PROGRESS_CLASSW, nullptr, WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                                   230, 524, 740, 20, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROGRESS_BAR)), hi, nullptr);
    if (HMODULE hUx = LoadLibraryW(L"uxtheme.dll")) {
        using PfnSetTheme = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
        if (auto pfn = reinterpret_cast<PfnSetTheme>(GetProcAddress(hUx, "SetWindowTheme"))) {
            pfn(st->prog_bar, L"", L"");
        }
        FreeLibrary(hUx);
    }
    SendMessageW(st->prog_bar, PBM_SETRANGE, 0, MAKELPARAM(0, 1000));
    SendMessageW(st->prog_bar, PBM_SETBARCOLOR, 0, kGold);
    SendMessageW(st->prog_bar, PBM_SETBKCOLOR, 0, kBgInput);

    // Log console
    st->edit_log = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                   WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                   230, 554, 740, 140, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LOG_EDIT)), hi, nullptr);
    SendMessageW(st->edit_log, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_mono), TRUE);

    load_telegram_ini(st);
    auto wim = auto_detect_winpe_wim();
    if (!wim.empty()) SetWindowTextW(st->edit_wim, wim.c_str());

    populate_disk_lists(st);
    if (!st->disks.empty()) SendMessageW(st->disk_listbox, LB_SETCURSEL, 0, 0);
    update_tab_visibility(st);
    append_log(st, "GHAZAL AUTO Disk Cloner Pro initialized (Legacy BIOS/MBR + UEFI/GPT Ready).");
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AppState* st = get_state(hwnd);

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<AppState*>(cs->lpCreateParams);
            st->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            enable_dark_title_bar(hwnd);

            st->font_title = CreateFontW(18, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_ui = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_bold = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_mono = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Consolas");
            st->br_main = CreateSolidBrush(kBgMain);
            st->br_panel = CreateSolidBrush(kBgPanel);
            st->br_input = CreateSolidBrush(kBgInput);
            st->br_sidebar = CreateSolidBrush(kBgSidebar);

            create_ui_controls(st, hwnd);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            paint_window_chrome(st, hdc, rc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (st && dis) paint_owner_button(dis, st);
            return TRUE;
        }
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, kBgMain);
            SetTextColor(hdc, kTextPrimary);
            return reinterpret_cast<LRESULT>(st->br_main);
        }
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, kBgMain);
            SetTextColor(hdc, kTextPrimary);
            return reinterpret_cast<LRESULT>(st->br_main);
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, kBgInput);
            SetTextColor(hdc, kTextPrimary);
            return reinterpret_cast<LRESULT>(st->br_input);
        }
        case WM_COMMAND: {
            if (!st) break;
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);

            if (id >= IDC_NAV_BACKUP && id <= IDC_NAV_USB) {
                st->active_tab = static_cast<TabMode>(id - IDC_NAV_BACKUP);
                update_tab_visibility(st);
                for (int i = 0; i < 5; ++i) InvalidateRect(st->nav_btns[i], nullptr, FALSE);
            } else if (id == IDC_VHD_MODE_COMBO && code == CBN_SELCHANGE) {
                update_tab_visibility(st);
            } else if (id == IDC_BTN_REFRESH) {
                populate_disk_lists(st);
                InvalidateRect(hwnd, nullptr, FALSE);
                append_log(st, "Storage list refreshed (" + std::to_string(st->disks.size()) + " disk(s)).");
            } else if (id == IDC_DISK_LISTBOX && code == LBN_SELCHANGE) {
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (id == IDC_FILE_BROWSE) {
                if (st->active_tab == kTabBackup || st->active_tab == kTabVhd) browse_save_gzimg(st);
                else browse_open_gzimg(st);
            } else if (id == IDC_WIM_BROWSE) {
                browse_open_wim(st);
            } else if (id == IDC_VHD_BROWSE) {
                browse_open_vhd(st);
            } else if (id == IDC_BTN_INSPECT) {
                do_inspect_image(st);
            } else if (id == IDC_BTN_ACTION) {
                start_active_operation(st);
            } else if (id == IDC_BTN_CANCEL) {
                st->cancel_flag.store(true);
                append_log(st, "Cancellation requested; waiting for worker threads...");
            }
            return 0;
        }
        case WM_APP_PROGRESS: {
            std::unique_ptr<LiveProgress> lp(reinterpret_cast<LiveProgress*>(lParam));
            if (st && lp) {
                int permille = 0;
                if (lp->bytes_total > 0) {
                    permille = static_cast<int>((static_cast<double>(lp->bytes_processed) / lp->bytes_total) * 1000.0);
                    permille = std::clamp(permille, 0, 1000);
                }
                SendMessageW(st->prog_bar, PBM_SETPOS, permille, 0);
                std::ostringstream ss;
                ss << (permille / 10) << "% | " << format_speed(lp->speed_bps)
                   << " | ETA " << format_eta(lp->eta_seconds);
                if (lp->bad_sectors_skipped > 0) ss << " | Bad:" << lp->bad_sectors_skipped;
                SetWindowTextW(st->lbl_status, to_wide(ss.str()).c_str());
            }
            return 0;
        }
        case WM_APP_LOG: {
            std::unique_ptr<std::string> msg_ptr(reinterpret_cast<std::string*>(lParam));
            if (st && msg_ptr) append_log(st, *msg_ptr);
            return 0;
        }
        case WM_APP_DONE: {
            std::unique_ptr<std::string> msg_ptr(reinterpret_cast<std::string*>(lParam));
            bool ok = (wParam != 0);
            if (st) {
                set_busy_ui(st, false);
                if (ok) SendMessageW(st->prog_bar, PBM_SETPOS, 1000, 0);
                if (msg_ptr) {
                    append_log(st, *msg_ptr);
                    SetWindowTextW(st->lbl_status, to_wide(ok ? "Completed!" : "Failed").c_str());
                    MessageBoxW(hwnd, to_wide(*msg_ptr).c_str(),
                                L"GHAZAL AUTO Disk Cloner Pro",
                                ok ? MB_ICONINFORMATION : MB_ICONERROR);
                }
                populate_disk_lists(st);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_CLOSE:
            if (st && st->busy.load()) {
                if (MessageBoxW(hwnd, L"An operation is running. Cancel and exit?",
                                L"GHAZAL AUTO", MB_ICONWARNING | MB_YESNO) != IDYES) {
                    return 0;
                }
                st->cancel_flag.store(true);
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st && st->worker.joinable()) st->worker.join();
            if (st) {
                if (st->font_title) DeleteObject(st->font_title);
                if (st->font_ui) DeleteObject(st->font_ui);
                if (st->font_bold) DeleteObject(st->font_bold);
                if (st->font_mono) DeleteObject(st->font_mono);
                if (st->br_main) DeleteObject(st->br_main);
                if (st->br_panel) DeleteObject(st->br_panel);
                if (st->br_input) DeleteObject(st->br_input);
                if (st->br_sidebar) DeleteObject(st->br_sidebar);
            }
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int run_main_window(HINSTANCE hInst, int nCmdShow) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    AppState st;
    st.hInst = hInst;
    Gdiplus::GdiplusStartupInput gsi{};
    Gdiplus::GdiplusStartup(&st.gdip_token, &gsi, nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"GhazalDiskClonerMainWnd";
    RegisterClassExW(&wc);

    RECT r{0, 0, 995, 715};
    AdjustWindowRectEx(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName,
        L"GHAZAL AUTO Disk Cloner Pro v1.0  (Legacy MBR + UEFI GPT)",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
        nullptr, nullptr, hInst, &st);
    if (!hwnd) {
        Gdiplus::GdiplusShutdown(st.gdip_token);
        return 1;
    }

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    Gdiplus::GdiplusShutdown(st.gdip_token);
    return static_cast<int>(msg.wParam);
}

}  // namespace ghazal
#endif
