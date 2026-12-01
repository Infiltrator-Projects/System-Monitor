// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file main_windows.c
 * @brief Native Win32 System Monitor presentation shell.
 *
 * Windows uses the same product hierarchy and Infiltratr design language as
 * the Linux application while keeping presentation native to Win32. Top-level
 * product pages live in the tab strip; Performance owns its own resource rail.
 * CPU, memory, storage, network, graphics identity and process data are live
 * through native adapters. Unimplemented Windows backends remain explicit
 * placeholders rather than redefining the shared product model.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "monitor_platform.h"
#include "overview_history.h"
#include "process_backend.h"
#include "presentation_contract.h"
#include "performance_view.h"
#include "windows_process_runtime.h"
#include "windows_theme.h"
#include "windows_volume_view.h"
#include "windows_service_view.h"
#include "windows_user_view.h"
#include "windows_startup_view.h"
#include "windows_history_view.h"

#include <infiltratr/core.h>
#include <infiltratr/design.h>
#include <infiltratr/format.h>

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <time.h>

#ifndef LSM_VERSION
#error "LSM_VERSION must be supplied from support/VERSION by the Windows build"
#endif

#define LSM_WINDOWS_TIMER_ID 1U
#define LSM_WINDOWS_REFRESH_MS 1000U
#define LSM_WINDOWS_HISTORY_CAPACITY 120U
#define LSM_WINDOWS_MENU_HEIGHT 32
#define LSM_WINDOWS_SUMMARY_HEIGHT 56
#define LSM_WINDOWS_TAB_HEIGHT 38
#define LSM_WINDOWS_STATUS_HEIGHT 30
#define LSM_WINDOWS_MESSAGE_START_BACKEND (WM_APP + 1)
#define LSM_WINDOWS_MAX_PERFORMANCE_ITEMS \
    (2U + LSM_MAX_DISKS + LSM_MAX_NETS + LSM_MAX_GPUS)
#include "windows_resources.h"


typedef struct {
    LsmPageType type;
    size_t index;
    RECT rect;
} LsmWindowsPerformanceItem;

typedef struct {
    HINSTANCE instance;
    HWND window;
    HWND process_list;
    HWND filesystem_list;
    HWND details_list;
    HWND services_list;
    HWND users_list;
    HWND startup_list;
    HWND app_history_list;
    LsmWindowsHistory *app_history;
    bool app_history_persistent;
    bool app_history_save_failed;
    ULONGLONG history_save_after;
    ULONGLONG startup_refresh_after;
    bool startup_inventory_current;
    ULONGLONG users_refresh_after;
    ULONGLONG services_refresh_after;
    uint64_t filesystem_generation;
    HFONT body_font;
    HFONT body_bold_font;
    HFONT caption_font;
    HFONT rail_value_font;
    HFONT title_font;
    HFONT heading_font;
    HFONT metric_font;
    HDC backbuffer_dc;
    HBITMAP backbuffer_bitmap;
    HGDIOBJ backbuffer_previous;
    int backbuffer_width;
    int backbuffer_height;
    HANDLE font_resources[LSM_WINDOWS_FONT_RESOURCE_COUNT];
    size_t font_resource_count;
    LsmMonitor monitor;
    bool startup_smoke;
    bool monitor_initialised;
    bool monitor_ready;
    /* UI-thread retry deadline; worker and native backend remain runtime-owned. */
    ULONGLONG process_retry_after_ms;
    LsmWindowsProcessRuntime process_runtime;
    LsmProcessInfo *processes;
    size_t process_count;
    bool process_list_current;
    LsmTabIndex active_page;
    LsmPageType active_performance_item;
    size_t active_performance_index;
    LsmWindowsTheme theme;
    int hovered_tab;
    int hovered_performance_item;
    int hovered_overview_item;
    int hovered_menu;
    bool tracking_mouse_leave;
    RECT page_tabs[LSM_TAB_COUNT];
    RECT overview_cards[LSM_OVERVIEW_METRIC_COUNT];
    LsmWindowsPerformanceItem
        performance_items[LSM_WINDOWS_MAX_PERFORMANCE_ITEMS];
    size_t performance_item_count;
    int performance_scroll_y;
    RECT file_menu_rect;
    RECT view_menu_rect;
    RECT help_menu_rect;
    wchar_t status_text[256];
    LsmOverviewHistory *overview_history;
    double cpu_history[LSM_WINDOWS_HISTORY_CAPACITY];
    double memory_history[LSM_WINDOWS_HISTORY_CAPACITY];
    size_t history_count;
    size_t history_position;
} LsmWindowsUiState;

enum {
    LSM_WINDOWS_ID_EXIT = 2000,
    LSM_WINDOWS_ID_ABOUT = 2001,
    LSM_WINDOWS_ID_THEME_SYSTEM = 2100,
    LSM_WINDOWS_ID_THEME_DAY = 2101,
    LSM_WINDOWS_ID_THEME_NIGHT = 2102
};

static LRESULT CALLBACK lsm_windows_window_proc(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam);
static LRESULT CALLBACK lsm_windows_about_proc(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam);
static void show_page(LsmWindowsUiState *state, LsmTabIndex page);
/* Observe the actual page's projection of a fresh native registration
 * inventory. Backend qualification separately exercises independent registry
 * and filesystem fixtures; an empty native inventory is a valid outcome. */
static bool qualify_startup_page(LsmWindowsUiState *state)
{
    LsmWindowsStartupRow *rows = NULL;
    size_t count = 0U;
    if (!lsm_windows_startup_collect(&rows, &count)) return false;
    show_page(state, LSM_TAB_STARTUP);
    bool okay = state->startup_inventory_current &&
                IsWindowVisible(state->startup_list) &&
                !IsWindowVisible(state->process_list) &&
                ListView_GetItemCount(state->startup_list) == (int)count;
    for (size_t i = 0U; okay && i < count; ++i) {
        wchar_t name[16385];
        LVITEMW item = {0};
        item.pszText = name;
        item.cchTextMax = (int)(sizeof(name) / sizeof(name[0]));
        (void)SendMessageW(state->startup_list, LVM_GETITEMTEXTW,
                          (WPARAM)i, (LPARAM)&item);
        if (wcscmp(name, rows[i].name[0] ? rows[i].name : L"(Default)") != 0) okay = false;
        wchar_t origin[100];
        item.iSubItem = 1;
        item.pszText = origin;
        item.cchTextMax = 100;
        (void)SendMessageW(state->startup_list, LVM_GETITEMTEXTW,
                          (WPARAM)i, (LPARAM)&item);
        if (wcscmp(origin, lsm_windows_startup_source(rows[i].source)) != 0) okay = false;
    }
    lsm_windows_startup_free(rows, count);
    show_page(state, LSM_TAB_PERFORMANCE);
    return okay && !IsWindowVisible(state->startup_list);
}

/* The qualification runner may be a service with no signed-in user.
 * Compare the actual session identity and station to independent WTS
 * enumeration; never count a service session as an interactive user. */
static bool qualify_users_page(LsmWindowsUiState *state)
{
    PWTS_SESSION_INFOW native = NULL;
    DWORD count = 0U;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0U, 1U, &native, &count) ||
        !native || !count) {
        if (native) WTSFreeMemory(native);
        return false;
    }
    show_page(state, LSM_TAB_USERS);
    const int displayed = ListView_GetItemCount(state->users_list);
    bool okay = displayed > 0 && IsWindowVisible(state->users_list) &&
                !IsWindowVisible(state->process_list);
    size_t matches = 0U;
    for (int row = 0; okay && row < displayed; ++row) {
        wchar_t value[257] = L"";
        LVITEMW item = {0};
        item.pszText = value;
        item.cchTextMax = 257;
        if (!SendMessageW(state->users_list, LVM_GETITEMTEXTW,
                           (WPARAM)row, (LPARAM)&item)) { okay = false; break; }
        wchar_t *end = NULL;
        const unsigned long id = wcstoul(value, &end, 10);
        if (!end || *end) { okay = false; break; }
        for (DWORD i = 0U; i < count; ++i) {
            if (native[i].SessionId != id) continue;
            item.iSubItem = 3;
            (void)SendMessageW(state->users_list, LVM_GETITEMTEXTW,
                               (WPARAM)row, (LPARAM)&item);
            const wchar_t *station = native[i].pWinStationName
                ? native[i].pWinStationName : L"";
            if (wcscmp(station, value) == 0) ++matches;
            break;
        }
    }
    WTSFreeMemory(native);
    show_page(state, LSM_TAB_PERFORMANCE);
    return okay && matches > 0U && !IsWindowVisible(state->users_list);
}

/* Compare the actual visible Services page to the native SCM query for
 * a stable built-in service, with no mutation of host services. */
static bool qualify_services_page(LsmWindowsUiState *state)
{
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) return false;
    SC_HANDLE service = OpenServiceW(manager, L"EventLog", SERVICE_QUERY_STATUS);
    SERVICE_STATUS_PROCESS native = {0};
    DWORD needed = 0U;
    const bool queried = service && QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
        (BYTE *)&native, (DWORD)sizeof(native), &needed);
    if (service) CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!queried) return false;
    show_page(state, LSM_TAB_SERVICES);
    const int count = ListView_GetItemCount(state->services_list);
    for (int row = 0; row < count; ++row) {
        wchar_t value[257] = L"";
        LVITEMW item = {0};
        item.pszText = value;
        item.cchTextMax = 257;
        (void)SendMessageW(state->services_list, LVM_GETITEMTEXTW, (WPARAM)row, (LPARAM)&item);
        if (lstrcmpiW(value, L"EventLog") != 0) continue;
        item.iSubItem = 2;
        (void)SendMessageW(state->services_list, LVM_GETITEMTEXTW, (WPARAM)row, (LPARAM)&item);
        if (native.dwCurrentState != SERVICE_RUNNING || wcscmp(value, L"Running") != 0 ||
            !IsWindowVisible(state->services_list) || IsWindowVisible(state->process_list))
            return false;
        show_page(state, LSM_TAB_PERFORMANCE);
        return !IsWindowVisible(state->services_list);
    }
    return false;
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous_instance,
                   LPSTR command_line, int show_command);

static LsmWindowsUiState *window_state(HWND window)
{
    return (LsmWindowsUiState *)GetWindowLongPtrW(window, GWLP_USERDATA);
}

static int performance_item_stride(const LsmWindowsUiState *state)
{
    return LSM_SIDE_BUTTON_HEIGHT + (int)state->theme.design->compact_spacing;
}

static void write_startup_smoke_status(const char *status)
{
    if (!status) return;

    HANDLE file = CreateFileW(
        L"windows-startup-smoke.txt", GENERIC_WRITE, FILE_SHARE_READ,
        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;

    DWORD written = 0U;
    (void)WriteFile(
        file, status, (DWORD)lstrlenA(status), &written, NULL);
    CloseHandle(file);
}

static void set_status(LsmWindowsUiState *state, const wchar_t *text)
{
    if (!state) return;
    const wchar_t *value = text ? text : L"";
    if (lstrcmpW(state->status_text, value) == 0) return;
    lstrcpynW(
        state->status_text, value,
        (int)(sizeof(state->status_text) / sizeof(state->status_text[0])));
    if (state->window) InvalidateRect(state->window, NULL, FALSE);
}

static void text_to_wide(const char *source, wchar_t *destination,
                         size_t capacity)
{
    if (!destination || capacity == 0U) return;
    destination[0] = L'\0';
    if (!source || !source[0] || capacity > (size_t)INT_MAX) return;

    const int converted = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, source, -1,
        destination, (int)capacity);
    if (converted <= 0) destination[0] = L'\0';
}

static COLORREF performance_colour_ref(LsmPageType type)
{
    const LsmPresentationColour colour =
        lsm_performance_colour_rgb(type);
    return RGB(colour.red, colour.green, colour.blue);
}

static void select_font(HDC dc, HFONT font)
{
    if (dc && font) (void)SelectObject(dc, font);
}

static void fill_solid(HDC dc, const RECT *rect, COLORREF colour)
{
    if (!dc || !rect) return;
    HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
    if (!brush) return;
    const COLORREF previous = SetDCBrushColor(dc, colour);
    FillRect(dc, rect, brush);
    if (previous != CLR_INVALID)
        (void)SetDCBrushColor(dc, previous);
}

static void draw_round_panel(HDC dc, const RECT *rect, COLORREF fill,
                             COLORREF border, int radius)
{
    if (!dc || !rect) return;
    HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
    HPEN pen = (HPEN)GetStockObject(DC_PEN);
    if (!brush || !pen) return;

    HGDIOBJ previous_brush = SelectObject(dc, brush);
    HGDIOBJ previous_pen = SelectObject(dc, pen);
    const COLORREF previous_fill = SetDCBrushColor(dc, fill);
    const COLORREF previous_border = SetDCPenColor(dc, border);
    RoundRect(dc, rect->left, rect->top, rect->right, rect->bottom,
              radius * 2, radius * 2);
    if (previous_fill != CLR_INVALID)
        (void)SetDCBrushColor(dc, previous_fill);
    if (previous_border != CLR_INVALID)
        (void)SetDCPenColor(dc, previous_border);
    SelectObject(dc, previous_brush);
    SelectObject(dc, previous_pen);
}

static void draw_text(HDC dc, const wchar_t *text, RECT rect, HFONT font,
                      COLORREF colour, UINT flags)
{
    if (!dc || !text) return;
    select_font(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, colour);
    DrawTextW(dc, text, -1, &rect, flags | DT_NOPREFIX);
}

static const wchar_t about_body_text[] =
    L"Native Windows presentation using the Infiltratr "
    L"Day/Night design contract and Linux product layout.\r\n\r\n"
    L"CPU, memory, disks, network adapters, graphics identity and processes "
    L"are live and read-only. Additional Windows telemetry remains under "
    L"active development.";

static int measure_wrapped_text_height(
    HWND reference_window, HFONT font,
    const wchar_t *text, int width)
{
    if (!reference_window || !font || !text || width <= 0)
        return 0;

    HDC dc = GetDC(reference_window);
    if (!dc) return 0;

    HGDIOBJ previous = SelectObject(dc, font);
    RECT measure = {0, 0, width, 0};
    const int result = DrawTextW(
        dc, text, -1, &measure,
        DT_LEFT | DT_TOP | DT_WORDBREAK | DT_CALCRECT);
    SelectObject(dc, previous);
    ReleaseDC(reference_window, dc);

    if (result <= 0) return 0;
    return measure.bottom - measure.top;
}

static RECT about_ok_rect(HWND window)
{
    RECT client = {0, 0, 0, 0};
    (void)GetClientRect(window, &client);
    RECT button = {
        client.right - 112,
        client.bottom - 54,
        client.right - 24,
        client.bottom - 20
    };
    return button;
}

static void paint_about_window(
    LsmWindowsUiState *state, HWND window, HDC dc)
{
    if (!state || !window || !dc) return;

    RECT client = {0, 0, 0, 0};
    if (!GetClientRect(window, &client)) return;
    fill_solid(dc, &client, state->theme.palette.background);

    RECT card = {
        18, 18,
        client.right - 18,
        client.bottom - 72
    };
    draw_round_panel(
        dc, &card, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    wchar_t version[64] = L"development";
    text_to_wide(
        LSM_VERSION, version,
        sizeof(version) / sizeof(version[0]));
    wchar_t heading[128];
    (void)swprintf(
        heading, sizeof(heading) / sizeof(heading[0]),
        L"System Monitor %ls", version);

    RECT title = {
        card.left + 18, card.top + 14,
        card.right - 18, card.top + 48
    };
    draw_text(
        dc, heading, title, state->heading_font,
        state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    RECT divider = {
        card.left + 18, card.top + 52,
        card.right - 18, card.top + 53
    };
    fill_solid(dc, &divider, state->theme.palette.border);

    RECT body = {
        card.left + 18, card.top + 66,
        card.right - 18, card.bottom - 18
    };
    draw_text(
        dc, about_body_text,
        body, state->body_font, state->theme.palette.summary,
        DT_LEFT | DT_TOP | DT_WORDBREAK);

    RECT button = about_ok_rect(window);
    draw_round_panel(
        dc, &button, state->theme.palette.card_hover,
        state->theme.palette.accent, (int)state->theme.design->control_radius);
    draw_text(
        dc, L"OK", button, state->body_bold_font,
        state->theme.palette.heading,
        DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static LRESULT CALLBACK lsm_windows_about_proc(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    LsmWindowsUiState *state =
        (LsmWindowsUiState *)GetWindowLongPtrW(window, GWLP_USERDATA);

    if (message == WM_NCCREATE) {
        const CREATESTRUCTW *create = (const CREATESTRUCTW *)lparam;
        state = create
            ? (LsmWindowsUiState *)create->lpCreateParams
            : NULL;
        SetWindowLongPtrW(
            window, GWLP_USERDATA, (LONG_PTR)state);
    }

    switch (message) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT paint;
            HDC dc = BeginPaint(window, &paint);
            paint_about_window(state, window, dc);
            EndPaint(window, &paint);
            return 0;
        }

        case WM_LBUTTONUP:
            if (state) {
                POINT point = {
                    GET_X_LPARAM(lparam),
                    GET_Y_LPARAM(lparam)
                };
                RECT button = about_ok_rect(window);
                if (PtInRect(&button, point)) {
                    DestroyWindow(window);
                    return 0;
                }
            }
            break;

        case WM_KEYDOWN:
            if (wparam == VK_RETURN || wparam == VK_ESCAPE) {
                DestroyWindow(window);
                return 0;
            }
            break;

        case WM_CLOSE:
            DestroyWindow(window);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(window, message, wparam, lparam);
}

static void show_about_window(LsmWindowsUiState *state)
{
    if (!state || !state->window || !state->instance) return;

    static const wchar_t about_class_name[] =
        L"SystemMonitorAbout";

    WNDCLASSEXW window_class;
    ZeroMemory(&window_class, sizeof(window_class));
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = lsm_windows_about_proc;
    window_class.hInstance = state->instance;
    window_class.hCursor = LoadCursorW(NULL, IDC_ARROW);
    window_class.hbrBackground = NULL;
    window_class.lpszClassName = about_class_name;

    if (!RegisterClassExW(&window_class) &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return;

    RECT owner = {0, 0, 0, 0};
    (void)GetWindowRect(state->window, &owner);

    const DWORD style =
        WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD ex_style = WS_EX_DLGMODALFRAME;
    const int client_width = 560;
    const int body_width = client_width - 72;
    int body_height = measure_wrapped_text_height(
        state->window, state->body_font,
        about_body_text, body_width);
    if (body_height < 78) body_height = 78;

    const int client_height = 174 + body_height;
    RECT window_rect = {
        0, 0, client_width, client_height
    };
    if (!AdjustWindowRectEx(
            &window_rect, style, FALSE, ex_style))
        return;

    const int width =
        window_rect.right - window_rect.left;
    const int height =
        window_rect.bottom - window_rect.top;
    const int x =
        owner.left + ((owner.right - owner.left) - width) / 2;
    const int y =
        owner.top + ((owner.bottom - owner.top) - height) / 2;

    HWND about = CreateWindowExW(
        ex_style,
        about_class_name,
        L"About System Monitor",
        style,
        x, y, width, height,
        state->window, NULL, state->instance, state);
    if (!about) return;

    const BOOL dark_titlebar =
        lsm_windows_theme_is_dark(&state->theme) ? TRUE : FALSE;
    (void)DwmSetWindowAttribute(
        about, 20U, &dark_titlebar, sizeof(dark_titlebar));

    EnableWindow(state->window, FALSE);
    ShowWindow(about, SW_SHOW);
    UpdateWindow(about);
    SetForegroundWindow(about);

    MSG message;
    while (IsWindow(about)) {
        const BOOL result = GetMessageW(
            &message, NULL, 0U, 0U);
        if (result <= 0) {
            if (result == 0)
                PostQuitMessage((int)message.wParam);
            break;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    EnableWindow(state->window, TRUE);
    SetForegroundWindow(state->window);
}

static void append_history(LsmWindowsUiState *state)
{
    if (!state || !state->monitor_ready) return;

    state->cpu_history[state->history_position] =
        state->monitor.cpu.usage_percent;
    state->memory_history[state->history_position] =
        state->monitor.memory.usage_percent;
    state->history_position =
        (state->history_position + 1U) % LSM_WINDOWS_HISTORY_CAPACITY;
    if (state->history_count < LSM_WINDOWS_HISTORY_CAPACITY)
        state->history_count++;
}

static bool record_completed_monitor_sample(LsmWindowsUiState *state)
{
    if (!state || !state->monitor_ready) return false;
    if (!state->overview_history)
        state->overview_history = lsm_overview_history_create();
    if (!state->overview_history ||
        !lsm_overview_history_record(
            state->overview_history, &state->monitor))
        return false;
    append_history(state);
    return true;
}

static double history_value(const double *history, size_t count,
                            size_t position, size_t logical_index)
{
    if (!history || count == 0U || logical_index >= count) return 0.0;
    size_t first = position >= count
        ? position - count
        : LSM_WINDOWS_HISTORY_CAPACITY - (count - position);
    const size_t index =
        (first + logical_index) % LSM_WINDOWS_HISTORY_CAPACITY;
    return history[index];
}

static void draw_history_graph(LsmWindowsUiState *state, HDC dc, RECT rect,
                               const double *history, size_t count,
                               size_t position, COLORREF line_colour)
{
    draw_round_panel(
        dc, &rect, state->theme.palette.surface,
        state->theme.palette.connection_border, (int)state->theme.design->card_radius);

    RECT inner = {
        rect.left + 14, rect.top + 14,
        rect.right - 14, rect.bottom - 14
    };
    HPEN grid_pen = CreatePen(PS_SOLID, 1, state->theme.palette.border);
    if (grid_pen) {
        HGDIOBJ previous = SelectObject(dc, grid_pen);
        for (int row = 1; row < 4; row++) {
            const int y = inner.top +
                ((inner.bottom - inner.top) * row) / 4;
            MoveToEx(dc, inner.left, y, NULL);
            LineTo(dc, inner.right, y);
        }
        SelectObject(dc, previous);
        DeleteObject(grid_pen);
    }

    if (count < 2U) return;

    HPEN graph_pen = CreatePen(PS_SOLID, 2, line_colour);
    if (!graph_pen) return;
    HGDIOBJ previous = SelectObject(dc, graph_pen);
    const int width = inner.right - inner.left;
    const int height = inner.bottom - inner.top;

    bool drawing = false;
    for (size_t index = 0U; index < count; index++) {
        const double value =
            history_value(history, count, position, index);
        if (!isfinite(value)) {
            drawing = false;
            continue;
        }
        const double bounded =
            value < 0.0 ? 0.0 : (value > 100.0 ? 100.0 : value);
        const int x = inner.left +
            (int)((index * (size_t)width) / (count - 1U));
        const int y = inner.bottom -
            (int)((bounded / 100.0) * (double)height);
        if (!drawing)
            MoveToEx(dc, x, y, NULL);
        else
            LineTo(dc, x, y);
        drawing = true;
    }

    SelectObject(dc, previous);
    DeleteObject(graph_pen);
}

static void draw_menu_strip(LsmWindowsUiState *state, HDC dc, int width)
{
    RECT menu = {0, 0, width, LSM_WINDOWS_MENU_HEIGHT};
    fill_solid(dc, &menu, state->theme.palette.panel);

    RECT divider = {
        0, LSM_WINDOWS_MENU_HEIGHT - 1,
        width, LSM_WINDOWS_MENU_HEIGHT
    };
    fill_solid(dc, &divider, state->theme.palette.border);

    SetRect(&state->file_menu_rect, 16, 0, 62, LSM_WINDOWS_MENU_HEIGHT);
    SetRect(&state->view_menu_rect, 68, 0, 122, LSM_WINDOWS_MENU_HEIGHT);
    SetRect(&state->help_menu_rect, 128, 0, 182, LSM_WINDOWS_MENU_HEIGHT);

    const RECT menu_rects[] = {
        state->file_menu_rect,
        state->view_menu_rect,
        state->help_menu_rect
    };
    const wchar_t *const names[] = {L"File", L"View", L"Help"};
    for (int index = 0; index < 3; index++) {
        if (state->hovered_menu == index) {
            RECT hover = menu_rects[index];
            hover.left -= 6;
            hover.right += 6;
            fill_solid(dc, &hover, state->theme.palette.card_hover);
        }
        draw_text(
            dc, names[index], menu_rects[index], state->body_font,
            state->hovered_menu == index
                ? state->theme.palette.title : state->theme.palette.summary,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
}

static void draw_summary_bar(LsmWindowsUiState *state, HDC dc, int width)
{
    const int screen_padding = (int)state->theme.design->screen_padding;
    const int control_spacing = (int)state->theme.design->control_spacing;
    RECT bar = {
        screen_padding,
        LSM_WINDOWS_MENU_HEIGHT + control_spacing,
        width - screen_padding,
        LSM_WINDOWS_MENU_HEIGHT + control_spacing +
            LSM_WINDOWS_SUMMARY_HEIGHT
    };
    draw_round_panel(
        dc, &bar, state->theme.palette.connection,
        state->theme.palette.connection_border, (int)state->theme.design->card_radius);

    LsmSummaryPerformanceView summary;
    lsm_summary_performance_view(
        state->monitor_ready ? &state->monitor : NULL, false, &summary);

    wchar_t captions[LSM_SUMMARY_COUNT][32];
    wchar_t values[LSM_SUMMARY_COUNT][LSM_SUMMARY_VIEW_VALUE_LEN];
    for (size_t index = 0U; index < LSM_SUMMARY_COUNT; index++) {
        text_to_wide(
            lsm_summary_label((LsmSummaryField)index),
            captions[index],
            sizeof(captions[index]) / sizeof(captions[index][0]));
        text_to_wide(
            summary.values[index],
            values[index],
            sizeof(values[index]) / sizeof(values[index][0]));
    }

    const int item_width =
        (bar.right - bar.left) / (int)LSM_SUMMARY_COUNT;
    for (size_t index = 0U; index < LSM_SUMMARY_COUNT; index++) {
        const int item = (int)index;
        RECT caption = {
            bar.left + item * item_width,
            bar.top + 10,
            bar.left + (item + 1) * item_width,
            bar.top + 30
        };
        RECT value = {
            caption.left, bar.top + 29,
            caption.right, bar.bottom - 8
        };
        draw_text(
            dc, captions[index], caption, state->body_font,
            state->theme.palette.summary, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        draw_text(
            dc, values[index], value, state->body_bold_font,
            state->theme.palette.heading, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

static void draw_page_tabs(LsmWindowsUiState *state, HDC dc, int width)
{
    const int top =
        LSM_WINDOWS_MENU_HEIGHT + (int)state->theme.design->control_spacing +
        LSM_WINDOWS_SUMMARY_HEIGHT + (int)state->theme.design->control_spacing;
    RECT strip = {0, top, width, top + LSM_WINDOWS_TAB_HEIGHT};
    fill_solid(dc, &strip, state->theme.palette.panel);

    int x = (int)state->theme.design->screen_padding;
    select_font(dc, state->body_bold_font);
    for (int index = 0; index < LSM_TAB_COUNT; index++) {
        wchar_t page_label[64];
        text_to_wide(
            lsm_tab_label((LsmTabIndex)index),
            page_label,
            sizeof(page_label) / sizeof(page_label[0]));
        SIZE text_size = {0, 0};
        (void)GetTextExtentPoint32W(
            dc, page_label,
            lstrlenW(page_label), &text_size);
        int tab_width = text_size.cx + 28;
        if (tab_width < 92) tab_width = 92;

        RECT tab = {
            x, top,
            x + tab_width,
            top + LSM_WINDOWS_TAB_HEIGHT
        };
        if (tab.right > width - (int)state->theme.design->screen_padding)
            tab.right = width - (int)state->theme.design->screen_padding;
        state->page_tabs[index] = tab;

        const bool active = index == (int)state->active_page;
        const bool hovered = index == state->hovered_tab;
        if (hovered && !active)
            fill_solid(dc, &tab, state->theme.palette.card_hover);
        if (active) {
            RECT underline = {
                tab.left + 8, tab.bottom - 3,
                tab.right - 8, tab.bottom
            };
            fill_solid(dc, &underline, state->theme.palette.accent);
        }
        draw_text(
            dc, page_label, tab,
            active ? state->body_bold_font : state->body_font,
            active ? state->theme.palette.accent : state->theme.palette.summary,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        x = tab.right;
        if (x >= width - (int)state->theme.design->screen_padding) {
            for (int hidden = index + 1;
                 hidden < LSM_TAB_COUNT; hidden++)
                SetRectEmpty(&state->page_tabs[hidden]);
            break;
        }
    }

    RECT divider = {
        0, strip.bottom - 1, width, strip.bottom
    };
    fill_solid(dc, &divider, state->theme.palette.border);
}

static RECT content_rect_for_client(const LsmWindowsUiState *state,
                                    int width, int height)
{
    const int top =
        LSM_WINDOWS_MENU_HEIGHT + (int)state->theme.design->control_spacing +
        LSM_WINDOWS_SUMMARY_HEIGHT + (int)state->theme.design->control_spacing +
        LSM_WINDOWS_TAB_HEIGHT + (int)state->theme.design->section_spacing;
    RECT rect = {
        (int)state->theme.design->screen_padding,
        top,
        width - (int)state->theme.design->screen_padding,
        height - LSM_WINDOWS_STATUS_HEIGHT -
            (int)state->theme.design->screen_padding
    };
    return rect;
}

static void draw_mini_history(
    LsmWindowsUiState *state, HDC dc, RECT rect,
    const double *history, COLORREF line_colour)
{
    draw_round_panel(
        dc, &rect, state->theme.palette.surface,
        state->theme.palette.connection_border, (int)state->theme.design->small_radius);

    if (!history || state->history_count < 2U) return;

    HPEN pen = CreatePen(PS_SOLID, 2, line_colour);
    if (!pen) return;
    HGDIOBJ previous = SelectObject(dc, pen);
    const int width = rect.right - rect.left - 8;
    const int height = rect.bottom - rect.top - 8;
    for (size_t index = 0U; index < state->history_count; index++) {
        const double value = history_value(
            history, state->history_count,
            state->history_position, index);
        const double bounded =
            value < 0.0 ? 0.0 : (value > 100.0 ? 100.0 : value);
        const int x = rect.left + 4 +
            (int)((index * (size_t)width) /
                  (state->history_count - 1U));
        const int y = rect.bottom - 4 -
            (int)((bounded / 100.0) * (double)height);
        if (index == 0U)
            MoveToEx(dc, x, y, NULL);
        else
            LineTo(dc, x, y);
    }
    SelectObject(dc, previous);
    DeleteObject(pen);
}

static void draw_performance_rail_item(
    LsmWindowsUiState *state, HDC dc, size_t slot,
    LsmPageType type, size_t device_index, RECT rect,
    const wchar_t *title, const wchar_t *value,
    const double *history, COLORREF line_colour)
{
    if (!state || slot >= LSM_WINDOWS_MAX_PERFORMANCE_ITEMS) return;
    state->performance_items[slot].type = type;
    state->performance_items[slot].index = device_index;
    state->performance_items[slot].rect = rect;
    const bool active =
        type == state->active_performance_item &&
        device_index == state->active_performance_index;
    const bool hovered = (int)slot == state->hovered_performance_item;
    draw_round_panel(
        dc, &rect,
        active ? state->theme.palette.selection :
            (hovered ? state->theme.palette.card_hover : state->theme.palette.panel),
        active ? line_colour :
            (hovered ? state->theme.palette.border : state->theme.palette.panel),
        (int)state->theme.design->control_radius);

    RECT sparkline = {
        rect.left + 8, rect.top + 12,
        rect.left + 72, rect.top + 56
    };
    draw_mini_history(
        state, dc, sparkline, history, line_colour);

    RECT title_rect = {
        sparkline.right + 8, rect.top + 8,
        rect.right - 8, rect.top + 31
    };
    RECT value_rect = {
        sparkline.right + 8, rect.top + 32,
        rect.right - 8, rect.bottom - 7
    };
    draw_text(
        dc, title, title_rect, state->body_bold_font,
        active ? line_colour : state->theme.palette.text,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    draw_text(
        dc, value, value_rect, state->rail_value_font,
        active ? state->theme.palette.selected_summary : state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void draw_metric_block(
    LsmWindowsUiState *state, HDC dc, RECT rect,
    const wchar_t *caption, const wchar_t *value)
{
    RECT caption_rect = {
        rect.left, rect.top,
        rect.right, rect.top + 18
    };
    RECT value_rect = {
        rect.left, rect.top + 18,
        rect.right, rect.bottom
    };
    draw_text(
        dc, caption, caption_rect, state->caption_font,
        state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    draw_text(
        dc, value, value_rect, state->metric_font,
        state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static int measure_text_width(HDC dc, HFONT font, const wchar_t *text)
{
    if (!dc || !font || !text) return 0;
    HGDIOBJ previous = SelectObject(dc, font);
    SIZE size = {0, 0};
    const int length = lstrlenW(text);
    if (length > 0)
        (void)GetTextExtentPoint32W(dc, text, length, &size);
    SelectObject(dc, previous);
    return size.cx;
}

static void draw_detail_pair(
    LsmWindowsUiState *state, HDC dc, RECT rect,
    const wchar_t *label, const wchar_t *value, int label_width)
{
    const int available = rect.right - rect.left;
    if (label_width < 40) label_width = 40;
    if (label_width > available - 48) label_width = available - 48;
    const int split = rect.left + label_width + 10;
    RECT label_rect = {
        rect.left, rect.top,
        split - 8, rect.bottom
    };
    RECT value_rect = {
        split, rect.top,
        rect.right, rect.bottom
    };
    draw_text(
        dc, label, label_rect, state->body_font,
        state->theme.palette.detail,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    draw_text(
        dc, value, value_rect, state->body_font,
        state->theme.palette.text,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void draw_memory_composition(
    LsmWindowsUiState *state, HDC dc, RECT rect)
{
    draw_round_panel(
        dc, &rect, state->theme.palette.surface,
        state->theme.palette.connection_border, 6);

    if (!state->monitor_ready || state->monitor.memory.total_bytes == 0U)
        return;

    const double total = (double)state->monitor.memory.total_bytes;
    double used_fraction =
        (double)state->monitor.memory.used_bytes / total;
    if (used_fraction < 0.0) used_fraction = 0.0;
    if (used_fraction > 1.0) used_fraction = 1.0;

    RECT used = rect;
    used.left += 2;
    used.top += 2;
    used.bottom -= 2;
    used.right = used.left +
        (int)((double)(rect.right - rect.left - 4) * used_fraction);
    if (used.right > used.left)
        fill_solid(dc, &used, RGB(0x1C, 0x32, 0x48));

    HPEN marker = CreatePen(PS_SOLID, 2, performance_colour_ref(LSM_PAGE_MEMORY));
    if (marker) {
        HGDIOBJ previous = SelectObject(dc, marker);
        const int x = used.right;
        MoveToEx(dc, x, rect.top + 2, NULL);
        LineTo(dc, x, rect.bottom - 2);
        SelectObject(dc, previous);
        DeleteObject(marker);
    }
}

static void draw_cpu_page(LsmWindowsUiState *state, HDC dc, RECT content)
{
    LsmCpuPerformanceView view;
    lsm_cpu_performance_view(
        state->monitor_ready ? &state->monitor : NULL, &view);

    wchar_t model[LSM_NAME_LEN];
    wchar_t metric_values[LSM_CPU_METRIC_COUNT]
                         [LSM_PERFORMANCE_VIEW_VALUE_LEN];
    wchar_t detail_values[LSM_CPU_DETAIL_COUNT]
                         [LSM_PERFORMANCE_VIEW_VALUE_LEN];
    text_to_wide(
        view.subtitle, model,
        sizeof(model) / sizeof(model[0]));
    for (int index = 0; index < LSM_CPU_METRIC_COUNT; index++) {
        text_to_wide(
            view.metrics[index], metric_values[index],
            sizeof(metric_values[index]) /
                sizeof(metric_values[index][0]));
    }
    for (int index = 0; index < LSM_CPU_DETAIL_COUNT; index++) {
        text_to_wide(
            view.details[index], detail_values[index],
            sizeof(detail_values[index]) /
                sizeof(detail_values[index][0]));
    }

    const int header_height = 54;
    const int scale_height = 26;
    const int details_height = 214;
    const int gap = 7;

    RECT header = {
        content.left, content.top,
        content.right, content.top + header_height
    };
    draw_round_panel(
        dc, &header, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    RECT title_rect = {
        header.left + 14, header.top + 6,
        header.left + 180, header.bottom - 6
    };
    RECT subtitle_rect = {
        title_rect.right + 12, header.top + 6,
        header.right - 14, header.bottom - 6
    };
    wchar_t cpu_title[32];
    text_to_wide(
        lsm_performance_page_title(LSM_PAGE_CPU),
        cpu_title, sizeof(cpu_title) / sizeof(cpu_title[0]));
    draw_text(
        dc, cpu_title, title_rect, state->title_font,
        state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    draw_text(
        dc, model, subtitle_rect, state->body_font,
        state->theme.palette.summary,
        DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    RECT scale = {
        content.left, header.bottom + gap,
        content.right, header.bottom + gap + scale_height
    };
    RECT scale_name = scale;
    scale_name.right = scale.left + 180;
    RECT scale_max = scale;
    scale_max.left = scale.right - 80;
    wchar_t cpu_graph_caption[64];
    wchar_t percent_scale_max[16];
    text_to_wide(
        lsm_cpu_graph_caption(),
        cpu_graph_caption,
        sizeof(cpu_graph_caption) / sizeof(cpu_graph_caption[0]));
    text_to_wide(
        lsm_percent_scale_max_label(),
        percent_scale_max,
        sizeof(percent_scale_max) / sizeof(percent_scale_max[0]));
    draw_text(
        dc, cpu_graph_caption, scale_name, state->body_font,
        state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    draw_text(
        dc, percent_scale_max, scale_max, state->body_font,
        state->theme.palette.summary,
        DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    RECT graph = {
        content.left,
        scale.bottom + gap,
        content.right,
        content.bottom - details_height - gap
    };
    if (graph.bottom < graph.top + LSM_PRIMARY_GRAPH_MIN_HEIGHT)
        graph.bottom = graph.top + LSM_PRIMARY_GRAPH_MIN_HEIGHT;
    draw_history_graph(
        state, dc, graph, state->cpu_history,
        state->history_count, state->history_position,
        performance_colour_ref(LSM_PAGE_CPU));

    RECT details = {
        content.left,
        graph.bottom + gap,
        content.right,
        content.bottom
    };
    draw_round_panel(
        dc, &details, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    const int pad = 14;
    const int metrics_width = 420;
    const int separator_x = details.left + pad + metrics_width;
    RECT separator = {
        separator_x, details.top + 12,
        separator_x + 1, details.bottom - 12
    };
    fill_solid(dc, &separator, state->theme.palette.border);

    wchar_t metric_names[LSM_CPU_METRIC_COUNT][64];
    for (int index = 0; index < LSM_CPU_METRIC_COUNT; index++) {
        text_to_wide(
            lsm_cpu_metric_label((LsmCpuMetricField)index),
            metric_names[index],
            sizeof(metric_names[index]) / sizeof(metric_names[index][0]));
    }
    const int metric_col_width = (metrics_width - 28) / 2;
    const int metric_row_height = 36;
    for (int index = 0; index < LSM_CPU_METRIC_COUNT; index++) {
        const LsmPresentationGridPosition position =
            lsm_cpu_metric_position((LsmCpuMetricField)index);
        const int col = (int)position.column;
        const int row = (int)position.row;
        RECT block = {
            details.left + pad + col * (metric_col_width + 28),
            details.top + 12 + row * metric_row_height,
            details.left + pad + col * (metric_col_width + 28) +
                metric_col_width,
            details.top + 12 + (row + 1) * metric_row_height
        };
        draw_metric_block(
            state, dc, block,
            metric_names[index], metric_values[index]);
    }

    wchar_t detail_names[LSM_CPU_DETAIL_COUNT][64];
    for (int index = 0; index < LSM_CPU_DETAIL_COUNT; index++) {
        text_to_wide(
            lsm_cpu_detail_label((LsmCpuDetailField)index),
            detail_names[index],
            sizeof(detail_names[index]) / sizeof(detail_names[index][0]));
    }
    const int info_left = separator_x + 18;
    const int info_width = details.right - pad - info_left;
    const int info_col_width = (info_width - 18) / 2;
    const int info_row_height = 25;
    int detail_label_width[2] = {0, 0};
    for (int index = 0; index < LSM_CPU_DETAIL_COUNT; index++) {
        const LsmPresentationGridPosition position =
            lsm_cpu_detail_position((LsmCpuDetailField)index);
        const int group = (int)position.column;
        const int measured = measure_text_width(
            dc, state->body_font, detail_names[index]);
        if (measured > detail_label_width[group])
            detail_label_width[group] = measured;
    }
    for (int group = 0; group < 2; group++) {
        if (detail_label_width[group] > info_col_width - 58)
            detail_label_width[group] = info_col_width - 58;
    }

    for (int index = 0; index < LSM_CPU_DETAIL_COUNT; index++) {
        const LsmPresentationGridPosition position =
            lsm_cpu_detail_position((LsmCpuDetailField)index);
        const int group = (int)position.column;
        const int row = (int)position.row;
        RECT pair = {
            info_left + group * (info_col_width + 18),
            details.top + 14 + row * info_row_height,
            info_left + group * (info_col_width + 18) +
                info_col_width,
            details.top + 14 + (row + 1) * info_row_height
        };
        draw_detail_pair(
            state, dc, pair,
            detail_names[index], detail_values[index],
            detail_label_width[group]);
    }
}

static void draw_memory_page(LsmWindowsUiState *state, HDC dc, RECT content)
{
    LsmMemoryPerformanceView view;
    lsm_memory_performance_view(
        state->monitor_ready ? &state->monitor : NULL, &view);

    wchar_t total_text[LSM_PERFORMANCE_VIEW_VALUE_LEN];
    wchar_t usage_values[LSM_MEMORY_METRIC_COUNT]
                        [LSM_PERFORMANCE_VIEW_VALUE_LEN];
    wchar_t hardware_values[LSM_MEMORY_DETAIL_COUNT]
                           [LSM_MEMORY_MODULE_VIEW_LEN];
    text_to_wide(
        view.subtitle, total_text,
        sizeof(total_text) / sizeof(total_text[0]));
    for (int index = 0; index < LSM_MEMORY_METRIC_COUNT; index++) {
        text_to_wide(
            view.metrics[index], usage_values[index],
            sizeof(usage_values[index]) /
                sizeof(usage_values[index][0]));
    }
    for (int index = 0; index < LSM_MEMORY_DETAIL_COUNT; index++) {
        text_to_wide(
            view.details[index], hardware_values[index],
            sizeof(hardware_values[index]) /
                sizeof(hardware_values[index][0]));
    }

    const int header_height = 72;
    const int composition_label_height = 24;
    const int composition_height = LSM_MEMORY_COMPOSITION_HEIGHT;
    const int details_height = 196;
    const int gap = 7;

    RECT header = {
        content.left, content.top,
        content.right, content.top + header_height
    };
    draw_round_panel(
        dc, &header, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    RECT title_rect = {
        header.left + 14, header.top + 5,
        header.left + 210, header.top + 37
    };
    RECT total_rect = {
        title_rect.right + 12, header.top + 5,
        header.right - 14, header.top + 37
    };
    RECT usage_name = {
        header.left + 14, header.top + 39,
        header.left + 220, header.bottom - 5
    };
    RECT usage_max = {
        header.right - 90, header.top + 39,
        header.right - 14, header.bottom - 5
    };
    wchar_t memory_title[32];
    text_to_wide(
        lsm_performance_page_title(LSM_PAGE_MEMORY),
        memory_title, sizeof(memory_title) / sizeof(memory_title[0]));
    draw_text(
        dc, memory_title, title_rect, state->title_font,
        state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    draw_text(
        dc, total_text, total_rect, state->body_font,
        state->theme.palette.summary,
        DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    wchar_t memory_graph_caption[64];
    wchar_t percent_scale_max[16];
    text_to_wide(
        lsm_memory_graph_caption(),
        memory_graph_caption,
        sizeof(memory_graph_caption) / sizeof(memory_graph_caption[0]));
    text_to_wide(
        lsm_percent_scale_max_label(),
        percent_scale_max,
        sizeof(percent_scale_max) / sizeof(percent_scale_max[0]));
    draw_text(
        dc, memory_graph_caption, usage_name, state->body_font,
        state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    draw_text(
        dc, percent_scale_max, usage_max, state->body_font,
        state->theme.palette.summary,
        DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    const int reserved_below_graph =
        composition_label_height + composition_height +
        details_height + (gap * 4);
    RECT graph = {
        content.left,
        header.bottom + gap,
        content.right,
        content.bottom - reserved_below_graph
    };
    if (graph.bottom < graph.top + LSM_PRIMARY_GRAPH_MIN_HEIGHT)
        graph.bottom = graph.top + LSM_PRIMARY_GRAPH_MIN_HEIGHT;
    draw_history_graph(
        state, dc, graph, state->memory_history,
        state->history_count, state->history_position,
        performance_colour_ref(LSM_PAGE_MEMORY));

    RECT composition_label = {
        content.left,
        graph.bottom + gap,
        content.right,
        graph.bottom + gap + composition_label_height
    };
    wchar_t composition_caption[64];
    text_to_wide(
        lsm_memory_composition_caption(),
        composition_caption,
        sizeof(composition_caption) / sizeof(composition_caption[0]));
    draw_text(
        dc, composition_caption, composition_label,
        state->body_font, state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    RECT composition = {
        content.left,
        composition_label.bottom,
        content.right,
        composition_label.bottom + composition_height
    };
    draw_memory_composition(state, dc, composition);

    RECT details = {
        content.left,
        composition.bottom + gap,
        content.right,
        content.bottom
    };
    draw_round_panel(
        dc, &details, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    wchar_t usage_names[LSM_MEMORY_METRIC_COUNT][64];
    for (int index = 0; index < LSM_MEMORY_METRIC_COUNT; index++) {
        text_to_wide(
            lsm_memory_metric_label((LsmMemoryMetricField)index),
            usage_names[index],
            sizeof(usage_names[index]) / sizeof(usage_names[index][0]));
    }
    const int pad = 14;
    const int usage_width = 460;
    const int separator_x = details.left + pad + usage_width;
    RECT separator = {
        separator_x, details.top + 12,
        separator_x + 1, details.bottom - 12
    };
    fill_solid(dc, &separator, state->theme.palette.border);

    const int metric_col_width = (usage_width - 30) / 2;
    const int metric_row_height = 34;
    for (int index = 0; index < LSM_MEMORY_METRIC_COUNT; index++) {
        const LsmPresentationGridPosition position =
            lsm_memory_metric_position((LsmMemoryMetricField)index);
        const int col = (int)position.column;
        const int row = (int)position.row;
        RECT block = {
            details.left + pad + col * (metric_col_width + 30),
            details.top + 10 + row * metric_row_height,
            details.left + pad + col * (metric_col_width + 30) +
                metric_col_width,
            details.top + 10 + (row + 1) * metric_row_height
        };
        draw_metric_block(
            state, dc, block,
            usage_names[index], usage_values[index]);
    }

    wchar_t hardware_names[LSM_MEMORY_DETAIL_COUNT][64];
    for (int index = 0; index < LSM_MEMORY_DETAIL_COUNT; index++) {
        text_to_wide(
            lsm_memory_detail_label((LsmMemoryDetailField)index),
            hardware_names[index],
            sizeof(hardware_names[index]) /
                sizeof(hardware_names[index][0]));
    }
    const int info_left = separator_x + 18;
    const int info_width = details.right - pad - info_left;
    int hardware_label_width = 0;
    for (int index = 0; index < LSM_MEMORY_DETAIL_COUNT; index++) {
        const int measured = measure_text_width(
            dc, state->body_font, hardware_names[index]);
        if (measured > hardware_label_width)
            hardware_label_width = measured;
    }
    if (hardware_label_width > info_width - 72)
        hardware_label_width = info_width - 72;

    for (int index = 0; index < LSM_MEMORY_DETAIL_COUNT; index++) {
        const LsmPresentationGridPosition position =
            lsm_memory_detail_position((LsmMemoryDetailField)index);
        const int row = (int)position.row;
        RECT pair = {
            info_left,
            details.top + 16 + row * 29,
            info_left + info_width,
            details.top + 16 + (row + 1) * 29
        };
        draw_detail_pair(
            state, dc, pair,
            hardware_names[index], hardware_values[index],
            hardware_label_width);
    }
}

static bool build_device_performance_view(
    const LsmWindowsUiState *state, LsmPageType type, size_t device_index,
    LsmDevicePerformanceView *view)
{
    if (!state || !view) return false;

    switch (type) {
        case LSM_PAGE_DISK:
            lsm_disk_performance_view(
                state->monitor_ready &&
                        device_index < state->monitor.disk_count
                    ? &state->monitor.disks[device_index] : NULL,
                device_index, view);
            return true;
        case LSM_PAGE_NETWORK:
            lsm_network_performance_view(
                state->monitor_ready &&
                        device_index < state->monitor.net_count
                    ? &state->monitor.nets[device_index] : NULL,
                device_index, false, view);
            return true;
        case LSM_PAGE_GPU:
            lsm_gpu_performance_view(
                state->monitor_ready &&
                        device_index < state->monitor.gpu_count
                    ? &state->monitor.gpus[device_index] : NULL,
                device_index, view);
            return true;
        default:
            return false;
    }
}

static void draw_device_performance_page(
    LsmWindowsUiState *state, HDC dc, RECT content,
    const LsmDevicePerformanceView *view, LsmPageType type)
{
    if (!state || !view) return;

    wchar_t title[LSM_PERFORMANCE_VIEW_VALUE_LEN];
    wchar_t subtitle[LSM_PERFORMANCE_VIEW_RAIL_LEN];
    text_to_wide(
        view->title, title, sizeof(title) / sizeof(title[0]));
    text_to_wide(
        view->subtitle, subtitle, sizeof(subtitle) / sizeof(subtitle[0]));

    RECT header = {
        content.left, content.top,
        content.right, content.top + 64
    };
    draw_round_panel(
        dc, &header, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    RECT title_rect = {
        header.left + 14, header.top + 6,
        header.right - 14, header.top + 34
    };
    RECT subtitle_rect = {
        header.left + 14, header.top + 34,
        header.right - 14, header.bottom - 6
    };
    draw_text(
        dc, title, title_rect, state->title_font,
        state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    draw_text(
        dc, subtitle, subtitle_rect, state->body_font,
        state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    RECT metrics = {
        content.left, header.bottom + 10,
        content.right, content.bottom
    };
    draw_round_panel(
        dc, &metrics, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    const int pad = 16;
    const int gap = 18;
    const int column_width =
        (metrics.right - metrics.left - (pad * 2) - gap) / 2;
    const int row_height = 54;

    for (size_t index = 0U; index < view->metric_count; index++) {
        wchar_t label[LSM_DEVICE_PERFORMANCE_LABEL_LEN];
        wchar_t value[LSM_PERFORMANCE_VIEW_VALUE_LEN];
        text_to_wide(
            view->metric_labels[index], label,
            sizeof(label) / sizeof(label[0]));
        text_to_wide(
            view->metric_values[index], value,
            sizeof(value) / sizeof(value[0]));

        const int column = (int)(index % 2U);
        const int row = (int)(index / 2U);
        RECT block = {
            metrics.left + pad + column * (column_width + gap),
            metrics.top + 14 + row * row_height,
            metrics.left + pad + column * (column_width + gap) +
                column_width,
            metrics.top + 14 + (row + 1) * row_height
        };
        if (block.bottom > metrics.bottom - 8)
            break;
        draw_metric_block(state, dc, block, label, value);
    }

    if (view->metric_count == 0U) {
        wchar_t resource[64];
        wchar_t message_text[192];
        text_to_wide(
            lsm_performance_page_title(type), resource,
            sizeof(resource) / sizeof(resource[0]));
        (void)swprintf(
            message_text,
            sizeof(message_text) / sizeof(message_text[0]),
            L"No native %ls telemetry is currently available.",
            resource);
        RECT message = {
            metrics.left + 18, metrics.top + 18,
            metrics.right - 18, metrics.top + 72
        };
        draw_text(
            dc, message_text,
            message, state->body_font, state->theme.palette.summary,
            DT_LEFT | DT_TOP | DT_WORDBREAK);
    }
}

static void draw_performance_page(
    LsmWindowsUiState *state, HDC dc, RECT content)
{
    RECT rail = {
        content.left, content.top,
        content.left + LSM_SIDEBAR_WIDTH,
        content.bottom
    };
    fill_solid(dc, &rail, state->theme.palette.panel);
    memset(
        state->performance_items, 0,
        sizeof(state->performance_items));
    state->performance_item_count = 0U;

    LsmCpuPerformanceView cpu_view;
    LsmMemoryPerformanceView memory_view;
    lsm_cpu_performance_view(
        state->monitor_ready ? &state->monitor : NULL, &cpu_view);
    lsm_memory_performance_view(
        state->monitor_ready ? &state->monitor : NULL, &memory_view);

    const size_t disk_count =
        state->monitor_ready ? state->monitor.disk_count : 0U;
    const size_t net_count =
        state->monitor_ready ? state->monitor.net_count : 0U;
    const size_t gpu_count =
        state->monitor_ready ? state->monitor.gpu_count : 0U;
    const size_t item_count =
        2U + disk_count + net_count + gpu_count;
    const int available_height =
        (rail.bottom - rail.top) - 16;
    const int total_height = item_count > 0U
        ? (int)item_count * performance_item_stride(state) -
            (int)state->theme.design->compact_spacing
        : 0;
    const int maximum_scroll =
        total_height > available_height
            ? total_height - available_height : 0;
    if (state->performance_scroll_y < 0)
        state->performance_scroll_y = 0;
    if (state->performance_scroll_y > maximum_scroll)
        state->performance_scroll_y = maximum_scroll;

    const int saved_dc = SaveDC(dc);
    IntersectClipRect(
        dc, rail.left, rail.top, rail.right, rail.bottom);

    size_t slot = 0U;
    int top = rail.top + 8 - state->performance_scroll_y;

#define DRAW_WINDOWS_PERFORMANCE_ITEM(resource_type, device_index, title_text, value_text, history_ptr) \
    do { \
        if (slot < LSM_WINDOWS_MAX_PERFORMANCE_ITEMS) { \
            wchar_t item_title[LSM_PERFORMANCE_VIEW_VALUE_LEN]; \
            wchar_t item_value[LSM_PERFORMANCE_VIEW_RAIL_LEN]; \
            text_to_wide( \
                (title_text), item_title, \
                sizeof(item_title) / sizeof(item_title[0])); \
            text_to_wide( \
                (value_text), item_value, \
                sizeof(item_value) / sizeof(item_value[0])); \
            RECT item = { \
                rail.left + 4, top, \
                rail.left + 4 + LSM_SIDE_BUTTON_WIDTH, \
                top + LSM_SIDE_BUTTON_HEIGHT \
            }; \
            draw_performance_rail_item( \
                state, dc, slot, (resource_type), (device_index), \
                item, item_title, item_value, (history_ptr), \
                performance_colour_ref((resource_type))); \
            (void)IntersectRect( \
                &state->performance_items[slot].rect, &item, &rail); \
            slot++; \
            top += performance_item_stride(state); \
        } \
    } while (0)

    DRAW_WINDOWS_PERFORMANCE_ITEM(
        LSM_PAGE_CPU, 0U,
        lsm_performance_page_title(LSM_PAGE_CPU),
        state->monitor_ready ? cpu_view.rail_value : "Initialising...",
        state->cpu_history);
    DRAW_WINDOWS_PERFORMANCE_ITEM(
        LSM_PAGE_MEMORY, 0U,
        lsm_performance_page_title(LSM_PAGE_MEMORY),
        state->monitor_ready ? memory_view.rail_value : "Initialising...",
        state->memory_history);

    for (size_t index = 0U; index < disk_count; index++) {
        LsmDevicePerformanceView view;
        (void)build_device_performance_view(
            state, LSM_PAGE_DISK, index, &view);
        DRAW_WINDOWS_PERFORMANCE_ITEM(
            LSM_PAGE_DISK, index,
            view.title, view.rail_value, NULL);
    }
    for (size_t index = 0U; index < net_count; index++) {
        LsmDevicePerformanceView view;
        (void)build_device_performance_view(
            state, LSM_PAGE_NETWORK, index, &view);
        DRAW_WINDOWS_PERFORMANCE_ITEM(
            LSM_PAGE_NETWORK, index,
            view.title, view.rail_value, NULL);
    }
    for (size_t index = 0U; index < gpu_count; index++) {
        LsmDevicePerformanceView view;
        (void)build_device_performance_view(
            state, LSM_PAGE_GPU, index, &view);
        DRAW_WINDOWS_PERFORMANCE_ITEM(
            LSM_PAGE_GPU, index,
            view.title, view.rail_value, NULL);
    }

#undef DRAW_WINDOWS_PERFORMANCE_ITEM

    state->performance_item_count = slot;
    if (saved_dc != 0)
        RestoreDC(dc, saved_dc);

    RECT separator = {
        rail.right, rail.top,
        rail.right + 1, rail.bottom
    };
    fill_solid(dc, &separator, state->theme.palette.border);

    RECT page = {
        rail.right + (int)state->theme.design->section_spacing,
        content.top,
        content.right,
        content.bottom
    };

    switch (state->active_performance_item) {
        case LSM_PAGE_CPU:
            draw_cpu_page(state, dc, page);
            break;
        case LSM_PAGE_MEMORY:
            draw_memory_page(state, dc, page);
            break;
        case LSM_PAGE_DISK:
        case LSM_PAGE_NETWORK:
        case LSM_PAGE_GPU: {
            LsmDevicePerformanceView view;
            (void)build_device_performance_view(
                state, state->active_performance_item,
                state->active_performance_index, &view);
            draw_device_performance_page(
                state, dc, page, &view,
                state->active_performance_item);
            break;
        }
        default: {
            LsmDevicePerformanceView unavailable;
            memset(&unavailable, 0, sizeof(unavailable));
            infiltratr_copy_string(
                unavailable.title, sizeof(unavailable.title),
                lsm_performance_page_title(
                    state->active_performance_item));
            infiltratr_copy_string(
                unavailable.subtitle, sizeof(unavailable.subtitle),
                "Native Windows collector not implemented yet");
            infiltratr_copy_string(
                unavailable.rail_value, sizeof(unavailable.rail_value),
                "N/A");
            draw_device_performance_page(
                state, dc, page, &unavailable,
                state->active_performance_item);
            break;
        }
    }
}


static double windows_overview_metric_value(
    const LsmOverviewSample *sample, LsmOverviewMetric metric,
    bool *available)
{
    if (available) *available = false;
    if (!sample || sample->gap) return 0.0;
#define OVERVIEW_VALUE(flag, value) \
    do { \
        if (available) *available = (flag); \
        return (flag) ? (value) : 0.0; \
    } while (0)
    switch (metric) {
        case LSM_OVERVIEW_CPU:
            OVERVIEW_VALUE(sample->cpu_available, sample->cpu_percent);
        case LSM_OVERVIEW_MEMORY:
            OVERVIEW_VALUE(sample->memory_available, sample->memory_percent);
        case LSM_OVERVIEW_DISK:
            OVERVIEW_VALUE(sample->disk_available, sample->disk_percent);
        case LSM_OVERVIEW_NETWORK:
            OVERVIEW_VALUE(
                sample->network_available, sample->network_bytes_per_sec);
        case LSM_OVERVIEW_GPU:
            OVERVIEW_VALUE(sample->gpu_available, sample->gpu_percent);
        case LSM_OVERVIEW_TEMPERATURE:
            OVERVIEW_VALUE(
                sample->temperature_available, sample->temperature_c);
        case LSM_OVERVIEW_CPU_PRESSURE:
            OVERVIEW_VALUE(
                sample->cpu_pressure_available,
                sample->cpu_pressure_percent);
        case LSM_OVERVIEW_MEMORY_PRESSURE:
            OVERVIEW_VALUE(
                sample->memory_pressure_available,
                sample->memory_pressure_percent);
        case LSM_OVERVIEW_IO_PRESSURE:
            OVERVIEW_VALUE(
                sample->io_pressure_available,
                sample->io_pressure_percent);
        case LSM_OVERVIEW_METRIC_COUNT:
            break;
    }
#undef OVERVIEW_VALUE
    return 0.0;
}

static COLORREF windows_overview_colour(LsmOverviewMetric metric)
{
    LsmPageType type = LSM_PAGE_CPU;
    switch (metric) {
        case LSM_OVERVIEW_MEMORY:
        case LSM_OVERVIEW_MEMORY_PRESSURE:
            type = LSM_PAGE_MEMORY;
            break;
        case LSM_OVERVIEW_DISK:
        case LSM_OVERVIEW_IO_PRESSURE:
            type = LSM_PAGE_DISK;
            break;
        case LSM_OVERVIEW_NETWORK:
            type = LSM_PAGE_NETWORK;
            break;
        case LSM_OVERVIEW_GPU:
            type = LSM_PAGE_GPU;
            break;
        case LSM_OVERVIEW_TEMPERATURE:
            type = LSM_PAGE_BATTERY;
            break;
        case LSM_OVERVIEW_CPU:
        case LSM_OVERVIEW_CPU_PRESSURE:
        case LSM_OVERVIEW_METRIC_COUNT:
            type = LSM_PAGE_CPU;
            break;
    }
    const LsmPresentationColour colour =
        lsm_performance_colour_rgb(type);
    return RGB(colour.red, colour.green, colour.blue);
}

static const wchar_t *windows_overview_title(LsmOverviewMetric metric)
{
    static const wchar_t *const titles[LSM_OVERVIEW_METRIC_COUNT] = {
        L"CPU", L"Memory", L"Disk activity", L"Network traffic", L"GPU",
        L"Temperature", L"CPU pressure", L"Memory pressure", L"I/O pressure"
    };
    return metric < LSM_OVERVIEW_METRIC_COUNT
        ? titles[metric] : L"Overview";
}

static void windows_overview_value_text(
    const LsmOverviewSample *sample, LsmOverviewMetric metric,
    wchar_t *buffer, size_t capacity)
{
    if (!buffer || capacity == 0U) return;
    buffer[0] = L'\0';
    bool available = false;
    const double value =
        windows_overview_metric_value(sample, metric, &available);
    char utf8[96];

    if (metric == LSM_OVERVIEW_NETWORK) {
        infiltratr_format_network(
            value, false, true, utf8, sizeof(utf8));
        if (!available)
            infiltratr_copy_string(utf8, sizeof(utf8), "N/A");
    } else if (metric == LSM_OVERVIEW_TEMPERATURE) {
        infiltratr_format_celsius(
            available, value, utf8, sizeof(utf8));
    } else {
        infiltratr_format_percent(
            available, value, utf8, sizeof(utf8));
    }
    text_to_wide(utf8, buffer, capacity);
}

static void draw_overview_sparkline(
    LsmWindowsUiState *state, HDC dc, RECT rect,
    LsmOverviewMetric metric)
{
    if (!state || !state->overview_history) return;
    const size_t count =
        lsm_overview_history_count(state->overview_history);
    if (count < 2U) return;

    double maximum =
        metric == LSM_OVERVIEW_NETWORK ? 0.0 :
        (metric == LSM_OVERVIEW_TEMPERATURE ? 120.0 : 100.0);
    if (metric == LSM_OVERVIEW_NETWORK) {
        for (size_t index = 0U; index < count; index++) {
            LsmOverviewSample sample;
            bool available = false;
            if (!lsm_overview_history_get(
                    state->overview_history, index, &sample))
                continue;
            const double value =
                windows_overview_metric_value(
                    &sample, metric, &available);
            if (available && value > maximum)
                maximum = value;
        }
        if (maximum <= 0.0) maximum = 1.0;
    }

    HPEN pen = CreatePen(
        PS_SOLID, 2, windows_overview_colour(metric));
    if (!pen) return;
    HGDIOBJ previous = SelectObject(dc, pen);
    bool drawing = false;
    size_t plotted = 0U;
    for (size_t index = 0U; index < count; index++) {
        LsmOverviewSample sample;
        bool available = false;
        if (!lsm_overview_history_get(
                state->overview_history, index, &sample))
            continue;
        const double value =
            windows_overview_metric_value(
                &sample, metric, &available);
        const int x = rect.left +
            (int)((index * (size_t)(rect.right - rect.left)) /
                  (count - 1U));
        if (!available) {
            drawing = false;
            continue;
        }
        double bounded = value;
        if (bounded < 0.0) bounded = 0.0;
        if (bounded > maximum) bounded = maximum;
        const int y = rect.bottom -
            (int)((bounded / maximum) *
                  (double)(rect.bottom - rect.top));
        if (!drawing)
            MoveToEx(dc, x, y, NULL);
        else
            LineTo(dc, x, y);
        drawing = true;
        plotted++;
    }
    (void)plotted;
    SelectObject(dc, previous);
    DeleteObject(pen);
}

static void draw_overview_page(
    LsmWindowsUiState *state, HDC dc, RECT content)
{
    if (!state) return;
    RECT title = {
        content.left, content.top,
        content.right, content.top + 36
    };
    draw_text(
        dc, L"Overview", title, state->title_font,
        state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    RECT subtitle = {
        content.left, content.top + 34,
        content.right, content.top + 58
    };
    draw_text(
        dc, L"Completed system samples retained independently of the open page",
        subtitle, state->body_font, state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    LsmOverviewSample latest;
    const bool have_latest =
        state->overview_history &&
        lsm_overview_history_latest(
            state->overview_history, &latest) &&
        !latest.gap;

    const int spacing = (int)state->theme.design->control_spacing;
    const int process_height = 104;
    const int grid_top = content.top + 66;
    const int grid_bottom = content.bottom - process_height - spacing;
    const int card_width =
        (content.right - content.left - 2 * spacing) / 3;
    const int card_height =
        (grid_bottom - grid_top - 2 * spacing) / 3;

    for (size_t index = 0U;
         index < LSM_OVERVIEW_METRIC_COUNT; index++) {
        const int column = (int)(index % 3U);
        const int row = (int)(index / 3U);
        RECT card = {
            content.left + column * (card_width + spacing),
            grid_top + row * (card_height + spacing),
            content.left + column * (card_width + spacing) + card_width,
            grid_top + row * (card_height + spacing) + card_height
        };
        state->overview_cards[index] = card;
        const bool hovered =
            state->hovered_overview_item == (int)index;
        draw_round_panel(
            dc, &card,
            hovered ? state->theme.palette.card_hover : state->theme.palette.card,
            hovered ? windows_overview_colour((LsmOverviewMetric)index)
                    : state->theme.palette.border,
            (int)state->theme.design->card_radius);

        RECT caption = {
            card.left + 14, card.top + 8,
            card.right - 14, card.top + 28
        };
        draw_text(
            dc, windows_overview_title((LsmOverviewMetric)index),
            caption, state->body_bold_font,
            state->theme.palette.summary,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        wchar_t value[96] = L"Initialising...";
        if (have_latest)
            windows_overview_value_text(
                &latest, (LsmOverviewMetric)index,
                value, sizeof(value) / sizeof(value[0]));
        RECT value_rect = {
            card.left + 14, card.top + 28,
            card.right - 14, card.top + 54
        };
        draw_text(
            dc, value, value_rect, state->metric_font,
            state->theme.palette.heading,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        RECT graph = {
            card.left + 14, card.top + 58,
            card.right - 14, card.bottom - 10
        };
        draw_overview_sparkline(
            state, dc, graph, (LsmOverviewMetric)index);
    }

    RECT process_card = {
        content.left, grid_bottom + spacing,
        content.right, content.bottom
    };
    draw_round_panel(
        dc, &process_card, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);
    RECT process_title = {
        process_card.left + 14, process_card.top + 8,
        process_card.right - 14, process_card.top + 30
    };
    draw_text(
        dc, L"Top CPU processes", process_title,
        state->body_bold_font, state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    size_t process_indices[LSM_OVERVIEW_TOP_PROCESS_COUNT];
    const size_t process_count = lsm_overview_top_cpu_processes(
        state->processes, state->process_count, process_indices);
    for (size_t row = 0U; row < LSM_OVERVIEW_TOP_PROCESS_COUNT; row++) {
        wchar_t line[320] = L"";
        if (row < process_count &&
            process_indices[row] != SIZE_MAX) {
            const LsmProcessInfo *process =
                &state->processes[process_indices[row]];
            wchar_t name[180];
            text_to_wide(
                process->name[0] ? process->name : "Unnamed process",
                name, sizeof(name) / sizeof(name[0]));
            (void)swprintf(
                line, sizeof(line) / sizeof(line[0]),
                L"%zu. %ls (PID %llu) - %.1f%% CPU, %.1f%% memory",
                row + 1U, name, (unsigned long long)process->pid,
                process->cpu_percent, process->memory_percent);
        } else if (row == 0U) {
            lstrcpyW(line, L"Waiting for process activity...");
        }
        RECT row_rect = {
            process_card.left + 14,
            process_card.top + 32 + (int)row * 21,
            process_card.right - 14,
            process_card.top + 53 + (int)row * 21
        };
        draw_text(
            dc, line, row_rect, state->body_font,
            state->theme.palette.text,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
}

static void draw_placeholder_page(
    LsmWindowsUiState *state, HDC dc, RECT content)
{
    RECT title = {
        content.left, content.top,
        content.right, content.top + 54
    };
    wchar_t page_title[64];
    text_to_wide(
        lsm_tab_label(state->active_page),
        page_title, sizeof(page_title) / sizeof(page_title[0]));
    draw_text(
        dc, page_title, title,
        state->title_font, state->theme.palette.heading,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    RECT card = {
        content.left, content.top + 66,
        content.right, content.top + 190
    };
    draw_round_panel(
        dc, &card, state->theme.palette.card,
        state->theme.palette.border, (int)state->theme.design->card_radius);

    RECT message = {
        card.left + 22, card.top + 22,
        card.right - 22, card.bottom - 22
    };
    draw_text(
        dc,
        L"This page is part of the Windows System Monitor shell. "
        L"Its native Windows backend is not implemented yet.",
        message, state->body_font, state->theme.palette.summary,
        DT_LEFT | DT_TOP | DT_WORDBREAK);
}

static void draw_process_page_header(
    LsmWindowsUiState *state, HDC dc, RECT content)
{
    RECT title = {
        content.left, content.top,
        content.right, content.top + 40
    };
    draw_text(
        dc, state->active_page == LSM_TAB_DETAILS ? L"Details" : L"Processes",
        title, state->title_font,
        state->theme.palette.heading, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RECT subtitle = {
        content.left, content.top + 40,
        content.right, content.top + 68
    };
    draw_text(
        dc, state->active_page == LSM_TAB_DETAILS
            ? L"Native process identities, threads, handles, cumulative CPU and I/O"
            : L"Native Windows process inventory and controls",
        subtitle, state->body_font,
        state->theme.palette.summary, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

static void draw_filesystem_page_header(
    LsmWindowsUiState *state, HDC dc, RECT content)
{
    RECT title = {content.left, content.top, content.right, content.top + 40};
    draw_text(dc, L"File Systems", title, state->title_font,
        state->theme.palette.heading, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RECT subtitle = {content.left, content.top + 40, content.right, content.top + 68};
    draw_text(dc, L"Native physical volumes; capacity is shown only when available",
        subtitle, state->body_font, state->theme.palette.summary,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void draw_status_bar(
    LsmWindowsUiState *state, HDC dc, int width, int height)
{
    RECT line = {
        0, height - LSM_WINDOWS_STATUS_HEIGHT - 1,
        width, height - LSM_WINDOWS_STATUS_HEIGHT
    };
    fill_solid(dc, &line, state->theme.palette.border);

    RECT status = {
        (int)state->theme.design->screen_padding,
        height - LSM_WINDOWS_STATUS_HEIGHT,
        width - (int)state->theme.design->screen_padding,
        height
    };
    draw_text(
        dc, state->status_text, status,
        state->body_font, state->theme.palette.subtle,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static bool ensure_backbuffer(
    LsmWindowsUiState *state, HDC target, int width, int height)
{
    if (!state || !target || width <= 0 || height <= 0) return false;
    if (!state->backbuffer_dc) {
        state->backbuffer_dc = CreateCompatibleDC(target);
        if (!state->backbuffer_dc) return false;
    }
    if (state->backbuffer_bitmap &&
        state->backbuffer_width == width &&
        state->backbuffer_height == height)
        return true;

    HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
    if (!bitmap) return false;
    HGDIOBJ previous = SelectObject(state->backbuffer_dc, bitmap);
    if (!previous || previous == HGDI_ERROR) {
        DeleteObject(bitmap);
        return false;
    }

    if (state->backbuffer_bitmap)
        DeleteObject(previous);
    else
        state->backbuffer_previous = previous;
    state->backbuffer_bitmap = bitmap;
    state->backbuffer_width = width;
    state->backbuffer_height = height;
    return true;
}

static void paint_window(LsmWindowsUiState *state, HDC target)
{
    if (!state || !target || !state->window) return;

    RECT client;
    if (!GetClientRect(state->window, &client)) return;
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (!ensure_backbuffer(state, target, width, height)) return;

    HDC dc = state->backbuffer_dc;
    fill_solid(dc, &client, state->theme.palette.background);
    draw_menu_strip(state, dc, width);
    draw_summary_bar(state, dc, width);
    draw_page_tabs(state, dc, width);

    const RECT content = content_rect_for_client(state, width, height);
    if (state->active_page == LSM_TAB_PERFORMANCE)
        draw_performance_page(state, dc, content);
    else if (state->active_page == LSM_TAB_PROCESSES ||
             state->active_page == LSM_TAB_DETAILS)
        draw_process_page_header(state, dc, content);
    else if (state->active_page == LSM_TAB_OVERVIEW)
        draw_overview_page(state, dc, content);
    else if (state->active_page == LSM_TAB_FILESYSTEMS)
        draw_filesystem_page_header(state, dc, content);
    else if (state->active_page == LSM_TAB_SERVICES) {
        RECT title = {content.left, content.top, content.right, content.top + 40};
        RECT subtitle = {content.left, content.top + 40, content.right, content.top + 68};
        draw_text(dc, L"Services", title, state->title_font, state->theme.palette.heading,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        draw_text(dc, L"Native Service Control Manager inventory and startup policy",
                  subtitle, state->body_font, state->theme.palette.summary,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    else if (state->active_page == LSM_TAB_USERS) {
        RECT title = {content.left, content.top, content.right, content.top + 40};
        RECT subtitle = {content.left, content.top + 40, content.right, content.top + 68};
        draw_text(dc, L"Users", title, state->title_font, state->theme.palette.heading,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        draw_text(dc, L"Native Windows terminal sessions and available account identities",
                  subtitle, state->body_font, state->theme.palette.summary,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    else if (state->active_page == LSM_TAB_STARTUP) {
        RECT title = {content.left, content.top, content.right, content.top + 40};
        RECT subtitle = {content.left, content.top + 40, content.right, content.top + 68};
        draw_text(dc, L"Startup Apps", title, state->title_font, state->theme.palette.heading,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        draw_text(dc, L"Native Run, RunOnce and Startup folder registrations; approval not inferred",
                  subtitle, state->body_font, state->theme.palette.summary,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    else if (state->active_page == LSM_TAB_APP_HISTORY) {
        RECT title = {content.left, content.top, content.right, content.top + 40};
        RECT subtitle = {content.left, content.top + 40, content.right, content.top + 68};
        draw_text(dc, L"App History", title, state->title_font, state->theme.palette.heading,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        draw_text(dc, L"Observed CPU time, I/O and peak memory by executable and account",
                  subtitle, state->body_font, state->theme.palette.summary,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    else
        draw_placeholder_page(state, dc, content);

    draw_status_bar(state, dc, width, height);
    BitBlt(target, 0, 0, width, height, dc, 0, 0, SRCCOPY);
}

static void apply_process_list_theme(LsmWindowsUiState *state)
{
    if (!state) return;
    const HWND lists[] = {state->process_list, state->filesystem_list,
                          state->details_list, state->services_list, state->users_list, state->startup_list, state->app_history_list};
    for (size_t i = 0U; i < sizeof(lists) / sizeof(lists[0]); ++i) {
        if (!lists[i]) continue;
        ListView_SetBkColor(lists[i], state->theme.palette.input);
        ListView_SetTextBkColor(lists[i], state->theme.palette.input);
        ListView_SetTextColor(lists[i], state->theme.palette.text);
        HWND header = ListView_GetHeader(lists[i]);
        if (header) InvalidateRect(header, NULL, TRUE);
        InvalidateRect(lists[i], NULL, TRUE);
    }
}

static void initialise_process_list(LsmWindowsUiState *state)
{
    if (!state || !state->process_list) return;

    SendMessageW(
        state->process_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    apply_process_list_theme(state);

    static const wchar_t *const headings[] = {
        L"Name", L"PID", L"CPU", L"Memory", L"User", L"Threads"
    };
    static const int widths[] = {300, 90, 90, 100, 190, 90};

    for (int index = 0; index < 6; index++) {
        LVCOLUMNW column;
        ZeroMemory(&column, sizeof(column));
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[index];
        column.cx = widths[index];
        column.iSubItem = index;
        SendMessageW(
            state->process_list, LVM_INSERTCOLUMNW,
            (WPARAM)index, (LPARAM)&column);
    }
}

static bool install_font_resource(
    LsmWindowsUiState *state, int resource_id)
{
    if (!state || !state->instance ||
        state->font_resource_count >= LSM_WINDOWS_FONT_RESOURCE_COUNT)
        return false;

    HRSRC resource = FindResourceW(
        state->instance, MAKEINTRESOURCEW(resource_id), RT_RCDATA);
    if (!resource) return false;

    const DWORD size = SizeofResource(state->instance, resource);
    HGLOBAL loaded = LoadResource(state->instance, resource);
    if (!loaded || size == 0U) return false;

    void *data = LockResource(loaded);
    if (!data) return false;

    DWORD fonts_added = 0U;
    HANDLE handle = AddFontMemResourceEx(
        data, size, NULL, &fonts_added);
    if (!handle || fonts_added == 0U) {
        if (handle) (void)RemoveFontMemResourceEx(handle);
        return false;
    }

    state->font_resources[state->font_resource_count++] = handle;
    return true;
}

static void remove_font_resources(LsmWindowsUiState *state)
{
    if (!state) return;
    while (state->font_resource_count > 0U) {
        const size_t index = --state->font_resource_count;
        HANDLE handle = state->font_resources[index];
        if (handle) (void)RemoveFontMemResourceEx(handle);
        state->font_resources[index] = NULL;
    }
}

static bool install_embedded_typography(LsmWindowsUiState *state)
{
    if (!state) return false;

    const int resources[] = {
        LSM_WINDOWS_FONT_UI_REGULAR,
        LSM_WINDOWS_FONT_UI_BOLD,
        LSM_WINDOWS_FONT_BRAND_REGULAR,
        LSM_WINDOWS_FONT_CAPTION_REGULAR,
        LSM_WINDOWS_FONT_HEADING_BOLD,
        LSM_WINDOWS_FONT_METRIC_REGULAR
    };
    for (size_t index = 0U;
         index < sizeof(resources) / sizeof(resources[0]); index++) {
        if (!install_font_resource(state, resources[index])) {
            remove_font_resources(state);
            return false;
        }
    }
    return true;
}

static HFONT create_font_exact(
    int height, int weight, const wchar_t *family)
{
    if (!family || !family[0]) return NULL;

    HFONT font = CreateFontW(
        height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, family);
    if (!font) return NULL;

    HDC dc = GetDC(NULL);
    if (!dc) {
        DeleteObject(font);
        return NULL;
    }

    HGDIOBJ previous = SelectObject(dc, font);
    wchar_t resolved[LF_FACESIZE] = L"";
    (void)GetTextFaceW(
        dc, (int)(sizeof(resolved) / sizeof(resolved[0])), resolved);
    SelectObject(dc, previous);
    ReleaseDC(NULL, dc);

    if (!resolved[0] || lstrcmpiW(resolved, family) != 0) {
        DeleteObject(font);
        return NULL;
    }
    return font;
}

static bool create_fonts(LsmWindowsUiState *state)
{
    if (!state) return false;
    const InfiltratrTypography *typography = infiltratr_typography();
    if (!typography ||
        typography->abi_version != INFILTRATR_TYPOGRAPHY_ABI)
        return false;

    /* Each native Windows role is backed by an exact verified embedded face.
     * GetTextFaceW in create_font_exact refuses silent Windows substitution. */
    wchar_t brand_family[LF_FACESIZE] = L"";
    text_to_wide(typography->brand_family, brand_family,
                 sizeof(brand_family) / sizeof(brand_family[0]));
    if (!brand_family[0]) return false;

    state->body_font =
        create_font_exact(-17, FW_NORMAL, L"MB Corpo S Text WEB");
    state->body_bold_font =
        create_font_exact(-17, FW_BOLD, L"MB Corpo S Text WEB");
    state->caption_font =
        create_font_exact(-15, FW_NORMAL, L"MB Corpo S Text WEB Cond");
    state->rail_value_font =
        create_font_exact(-15, FW_NORMAL, L"MB Corpo A Screen1 Cond WEB");
    state->title_font =
        create_font_exact(-24, FW_NORMAL, brand_family);
    state->heading_font =
        create_font_exact(-19, FW_BOLD, L"MB Corpo S Title WEB");
    state->metric_font =
        create_font_exact(-21, FW_NORMAL, L"MB Corpo A Screen1 Cond WEB");

    return state->body_font && state->body_bold_font &&
        state->caption_font && state->rail_value_font &&
        state->title_font && state->heading_font && state->metric_font;
}

static bool initialise_filesystem_list(LsmWindowsUiState *state)
{
    state->filesystem_list = CreateWindowExW(0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->filesystem_list) return false;
    SendMessageW(state->filesystem_list, WM_SETFONT,
                 (WPARAM)state->body_font, TRUE);
    SendMessageW(state->filesystem_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static const wchar_t *const headings[] = {L"Volume", L"Mount point",
        L"File system", L"Total bytes", L"Used bytes", L"Free bytes", L"Used"};
    static const int widths[] = {350, 190, 100, 150, 150, 150, 90};
    for (int index = 0; index < 7; ++index) {
        LVCOLUMNW column = {0};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[index];
        column.cx = widths[index];
        column.iSubItem = index;
        if (SendMessageW(state->filesystem_list, LVM_INSERTCOLUMNW,
                         (WPARAM)index, (LPARAM)&column) < 0) return false;
    }
    apply_process_list_theme(state);
    return true;
}

static bool initialise_details_list(LsmWindowsUiState *state)
{
    state->details_list = CreateWindowExW(0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->details_list) return false;
    SendMessageW(state->details_list, WM_SETFONT, (WPARAM)state->body_font, TRUE);
    SendMessageW(state->details_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static const wchar_t *const headings[] = {L"Name", L"PID", L"Parent PID",
        L"User", L"Threads", L"Handles", L"CPU time (ns)", L"Read bytes",
        L"Write bytes", L"Executable"};
    static const int widths[] = {240, 90, 90, 180, 90, 90, 170, 150, 150, 400};
    for (int column_index = 0; column_index < 10; ++column_index) {
        LVCOLUMNW column = {0};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[column_index];
        column.cx = widths[column_index];
        column.iSubItem = column_index;
        if (SendMessageW(state->details_list, LVM_INSERTCOLUMNW,
                         (WPARAM)column_index, (LPARAM)&column) < 0) return false;
    }
    apply_process_list_theme(state);
    return true;
}

static bool initialise_services_list(LsmWindowsUiState *state)
{
    state->services_list = CreateWindowExW(0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->services_list) return false;
    SendMessageW(state->services_list, WM_SETFONT, (WPARAM)state->body_font, TRUE);
    SendMessageW(state->services_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static const wchar_t *const headings[] = {L"Service", L"Display name",
        L"Status", L"PID", L"Startup"};
    static const int widths[] = {250, 320, 130, 100, 130};
    for (int i = 0; i < 5; ++i) {
        LVCOLUMNW column = {0};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[i];
        column.cx = widths[i];
        column.iSubItem = i;
        if (SendMessageW(state->services_list, LVM_INSERTCOLUMNW,
                          (WPARAM)i, (LPARAM)&column) < 0) return false;
    }
    apply_process_list_theme(state);
    return true;
}

static bool initialise_users_list(LsmWindowsUiState *state)
{
    state->users_list = CreateWindowExW(0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->users_list) return false;
    SendMessageW(state->users_list, WM_SETFONT, (WPARAM)state->body_font, TRUE);
    SendMessageW(state->users_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static const wchar_t *const headings[] = {L"Session ID", L"User", L"Domain",
        L"Station", L"Connection state"};
    static const int widths[] = {110, 230, 200, 220, 150};
    for (int i = 0; i < 5; ++i) {
        LVCOLUMNW column = {0};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[i];
        column.cx = widths[i];
        column.iSubItem = i;
        if (SendMessageW(state->users_list, LVM_INSERTCOLUMNW,
                         (WPARAM)i, (LPARAM)&column) < 0) return false;
    }
    apply_process_list_theme(state);
    return true;
}

static bool initialise_startup_list(LsmWindowsUiState *state)
{
    state->startup_list = CreateWindowExW(0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->startup_list) return false;
    SendMessageW(state->startup_list, WM_SETFONT, (WPARAM)state->body_font, TRUE);
    SendMessageW(state->startup_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static const wchar_t *const headings[] = {L"Name", L"Source", L"Registration", L"Command / path"};
    static const int widths[] = {230, 230, 150, 480};
    for (int i = 0; i < 4; ++i) {
        LVCOLUMNW column = {0};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[i];
        column.cx = widths[i];
        column.iSubItem = i;
        if (SendMessageW(state->startup_list, LVM_INSERTCOLUMNW,
                         (WPARAM)i, (LPARAM)&column) < 0) return false;
    }
    apply_process_list_theme(state);
    return true;
}

static bool initialise_app_history_list(LsmWindowsUiState *state)
{
    state->app_history_list = CreateWindowExW(0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->app_history_list) return false;
    SendMessageW(state->app_history_list, WM_SETFONT, (WPARAM)state->body_font, TRUE);
    SendMessageW(state->app_history_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static const wchar_t *const headings[] = {L"Application", L"User", L"CPU time (s)",
        L"Active time (s)", L"I/O read (bytes)", L"I/O written (bytes)", L"Peak memory (bytes)",
        L"Executable"};
    static const int widths[] = {220, 150, 120, 125, 155, 155, 160, 480};
    for (int i = 0; i < 8; ++i) {
        LVCOLUMNW column = {0};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)headings[i];
        column.cx = widths[i];
        column.iSubItem = i;
        if (SendMessageW(state->app_history_list, LVM_INSERTCOLUMNW,
                         (WPARAM)i, (LPARAM)&column) < 0) return false;
    }
    state->app_history = state->startup_smoke ? NULL : lsm_windows_history_open_default();
    state->app_history_persistent = state->app_history != NULL;
    if (!state->app_history) state->app_history = lsm_windows_history_open(NULL);
    apply_process_list_theme(state);
    return state->app_history != NULL;
}

static bool create_children(LsmWindowsUiState *state)
{
    if (!state || !state->window) return false;

    state->process_list = CreateWindowExW(
        0U, WC_LISTVIEWW, L"",
        WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, state->window, NULL, state->instance, NULL);
    if (!state->process_list) return false;

    SendMessageW(
        state->process_list, WM_SETFONT,
        (WPARAM)state->body_font, TRUE);
    initialise_process_list(state);
    return initialise_filesystem_list(state) && initialise_details_list(state) &&
           initialise_services_list(state) && initialise_users_list(state) &&
           initialise_startup_list(state) && initialise_app_history_list(state);
}

static void layout_process_list(LsmWindowsUiState *state)
{
    if (!state || !state->window || !state->process_list) return;

    RECT client;
    if (!GetClientRect(state->window, &client)) return;
    const RECT content =
        content_rect_for_client(state, client.right, client.bottom);

    const int top = content.top + 78;
    MoveWindow(
        state->process_list,
        content.left, top,
        content.right - content.left,
        content.bottom - top,
        TRUE);
    if (state->filesystem_list)
        MoveWindow(state->filesystem_list, content.left, top,
                   content.right - content.left, content.bottom - top, TRUE);
    if (state->details_list)
        MoveWindow(state->details_list, content.left, top,
                   content.right - content.left, content.bottom - top, TRUE);
    if (state->services_list)
        MoveWindow(state->services_list, content.left, top,
                   content.right - content.left, content.bottom - top, TRUE);
    if (state->users_list)
        MoveWindow(state->users_list, content.left, top,
                   content.right - content.left, content.bottom - top, TRUE);
    if (state->startup_list)
        MoveWindow(state->startup_list, content.left, top,
                   content.right - content.left, content.bottom - top, TRUE);
    if (state->app_history_list)
        MoveWindow(state->app_history_list, content.left, top,
                   content.right - content.left, content.bottom - top, TRUE);
}

static void update_process_visibility(LsmWindowsUiState *state)
{
    if (!state || !state->process_list) return;
    ShowWindow(
        state->process_list,
        state->active_page == LSM_TAB_PROCESSES
            ? SW_SHOW : SW_HIDE);
    if (state->filesystem_list)
        ShowWindow(state->filesystem_list,
            state->active_page == LSM_TAB_FILESYSTEMS ? SW_SHOW : SW_HIDE);
    if (state->details_list)
        ShowWindow(state->details_list,
            state->active_page == LSM_TAB_DETAILS ? SW_SHOW : SW_HIDE);
    if (state->services_list)
        ShowWindow(state->services_list,
            state->active_page == LSM_TAB_SERVICES ? SW_SHOW : SW_HIDE);
    if (state->users_list)
        ShowWindow(state->users_list,
            state->active_page == LSM_TAB_USERS ? SW_SHOW : SW_HIDE);
    if (state->startup_list)
        ShowWindow(state->startup_list,
            state->active_page == LSM_TAB_STARTUP ? SW_SHOW : SW_HIDE);
    if (state->app_history_list)
        ShowWindow(state->app_history_list,
            state->active_page == LSM_TAB_APP_HISTORY ? SW_SHOW : SW_HIDE);
}

static void list_view_set_text(HWND list, int row, int column,
                               wchar_t *text)
{
    LVITEMW item;
    ZeroMemory(&item, sizeof(item));
    item.iSubItem = column;
    item.pszText = text;
    SendMessageW(list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&item);
}

static bool set_filesystem_cell(HWND list, int row, int column, wchar_t *text)
{
    LVITEMW item = {0};
    item.iSubItem = column;
    item.pszText = text;
    return SendMessageW(list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&item) != 0;
}

static bool append_filesystem_row(HWND list, int row, const LsmPartitionInfo *volume)
{
    wchar_t value[LSM_PATH_LEN];
    text_to_wide(volume->device, value, sizeof(value) / sizeof(value[0]));
    if (!value[0]) return false;
    LVITEMW item = {0};
    item.mask = LVIF_TEXT;
    item.iItem = row;
    item.pszText = value;
    if (SendMessageW(list, LVM_INSERTITEMW, 0, (LPARAM)&item) != row)
        return false;
    text_to_wide(volume->mount_point, value, sizeof(value) / sizeof(value[0]));
    if (!value[0]) lstrcpyW(value, L"N/A");
    if (!set_filesystem_cell(list, row, 1, value)) return false;
    text_to_wide(volume->filesystem, value, sizeof(value) / sizeof(value[0]));
    if (!value[0]) lstrcpyW(value, L"N/A");
    if (!set_filesystem_cell(list, row, 2, value)) return false;
    if (!volume->usage_known) {
        for (int column = 3; column < 7; ++column)
            if (!set_filesystem_cell(list, row, column, L"N/A")) return false;
        return true;
    }
    const uint64_t quantities[] = {volume->total_bytes, volume->used_bytes,
        volume->total_bytes - volume->used_bytes};
    for (int column = 3; column < 6; ++column) {
        (void)swprintf(value, sizeof(value) / sizeof(value[0]), L"%llu",
                       (unsigned long long)quantities[column - 3]);
        if (!set_filesystem_cell(list, row, column, value)) return false;
    }
    if (volume->total_bytes == 0U) lstrcpyW(value, L"N/A");
    else (void)swprintf(value, sizeof(value) / sizeof(value[0]), L"%.1f%%",
        (double)((long double)volume->used_bytes * 100.0L /
                 (long double)volume->total_bytes));
    return set_filesystem_cell(list, row, 6, value);
}

static void refresh_filesystems(LsmWindowsUiState *state)
{
    if (!state || !state->filesystem_list) return;
    if (!state->monitor_ready || state->monitor.sample_generation == 0U) {
        set_status(state, L"File Systems - waiting for native volume snapshot");
        return;
    }
    if (state->filesystem_generation == state->monitor.sample_generation)
        return;
    const LsmPartitionInfo *rows[LSM_WINDOWS_VOLUME_VIEW_MAX];
    size_t count = 0U;
    if (!lsm_windows_volume_view(&state->monitor, rows,
                                 LSM_WINDOWS_VOLUME_VIEW_MAX, &count)) {
        set_status(state, L"File Systems - inconsistent snapshot; previous rows retained");
        return;
    }
    HWND list = state->filesystem_list;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    bool okay = true;
    for (size_t index = 0U; index < count; ++index)
        if (!append_filesystem_row(list, (int)index, rows[index])) {
            okay = false;
            break;
        }
    if (!okay) (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    if (!okay) {
        set_status(state, L"File Systems - unable to display complete volume inventory");
        return;
    }
    state->filesystem_generation = state->monitor.sample_generation;
    wchar_t status[160];
    if (count == 0U) lstrcpyW(status, L"File Systems - no mapped physical volumes reported");
    else (void)swprintf(status, sizeof(status) / sizeof(status[0]),
        L"%zu unique native physical volumes", count);
    set_status(state, status);
}

static void refresh_startup(LsmWindowsUiState *state)
{
    if (!state || !state->startup_list) return;
    const ULONGLONG now = GetTickCount64();
    if (now < state->startup_refresh_after) return;
    state->startup_refresh_after = now + 10000ULL;
    state->startup_inventory_current = false;
    LsmWindowsStartupRow *rows = NULL;
    size_t count = 0U;
    if (!lsm_windows_startup_collect(&rows, &count)) {
        set_status(state, L"Startup Apps - inventory unavailable; previous registrations retained");
        return;
    }
    HWND list = state->startup_list;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    bool okay = true;
    for (size_t i = 0U; i < count; ++i) {
        LsmWindowsStartupRow *row = &rows[i];
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = (int)i;
        item.pszText = row->name[0] ? row->name : (wchar_t *)L"(Default)";
        if (SendMessageW(list, LVM_INSERTITEMW, 0, (LPARAM)&item) != (LRESULT)i ||
            !set_filesystem_cell(list, (int)i, 1, (wchar_t *)lsm_windows_startup_source(row->source)) ||
            !set_filesystem_cell(list, (int)i, 2, (wchar_t *)L"Registered") ||
            !set_filesystem_cell(list, (int)i, 3, row->command_available ? row->command : (wchar_t *)L"N/A")) {
            okay = false;
            break;
        }
    }
    lsm_windows_startup_free(rows, count);
    if (!okay) (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    state->startup_inventory_current = okay;
    wchar_t status[160];
    if (okay) (void)swprintf(status, 160U,
        L"%zu startup registrations; effective approval state unavailable", count);
    else lstrcpyW(status, L"Startup Apps - unable to display complete inventory");
    set_status(state, status);
}

static void refresh_users(LsmWindowsUiState *state)
{
    if (!state || !state->users_list) return;
    const ULONGLONG now = GetTickCount64();
    if (now < state->users_refresh_after) return;
    state->users_refresh_after = now + 5000ULL;
    LsmWindowsSessionRow *rows = NULL;
    size_t count = 0U;
    if (!lsm_windows_sessions_collect(&rows, &count)) {
        set_status(state, L"Users - native session inventory unavailable; previous rows retained");
        return;
    }
    HWND list = state->users_list;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    bool okay = true;
    size_t logged_in = 0U, unavailable = 0U;
    for (size_t i = 0U; i < count; ++i) {
        LsmWindowsSessionRow *row = &rows[i];
        wchar_t id[32];
        (void)swprintf(id, 32U, L"%lu", (unsigned long)row->id);
        if (!row->username_available) ++unavailable;
        else if (row->username[0]) ++logged_in;
        const wchar_t *user = row->username_available
            ? (row->username[0] ? row->username : L"No logged-in user") : L"N/A";
        const wchar_t *domain = row->domain_available
            ? (row->domain[0] ? row->domain : L"-") : L"N/A";
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = (int)i;
        item.pszText = id;
        if (SendMessageW(list, LVM_INSERTITEMW, 0, (LPARAM)&item) != (LRESULT)i ||
            !set_filesystem_cell(list, (int)i, 1, (wchar_t *)user) ||
            !set_filesystem_cell(list, (int)i, 2, (wchar_t *)domain) ||
            !set_filesystem_cell(list, (int)i, 3, row->station) ||
            !set_filesystem_cell(list, (int)i, 4, (wchar_t *)lsm_windows_session_state(row->state))) {
            okay = false;
            break;
        }
    }
    free(rows);
    if (!okay) (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    wchar_t status[160];
    if (okay) (void)swprintf(status, 160U,
        L"%zu sessions; %zu signed-in; %zu account identities unavailable",
        count, logged_in, unavailable);
    else lstrcpyW(status, L"Users - unable to display complete session inventory");
    set_status(state, status);
}

static void refresh_services(LsmWindowsUiState *state)
{
    if (!state || !state->services_list) return;
    const ULONGLONG now = GetTickCount64();
    if (now < state->services_refresh_after) return;
    state->services_refresh_after = now + 5000ULL;
    LsmWindowsServiceRow *rows = NULL;
    size_t count = 0U;
    if (!lsm_windows_services_collect(&rows, &count)) {
        set_status(state, L"Services - native inventory unavailable; previous rows retained");
        return;
    }
    HWND list = state->services_list;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    bool okay = true;
    for (size_t i = 0U; i < count; ++i) {
        LsmWindowsServiceRow *row = &rows[i];
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = (int)i;
        item.pszText = row->name;
        wchar_t pid[32];
        if (row->pid) (void)swprintf(pid, 32U, L"%lu", (unsigned long)row->pid);
        else lstrcpyW(pid, L"N/A");
        if (SendMessageW(list, LVM_INSERTITEMW, 0, (LPARAM)&item) != (LRESULT)i ||
            !set_filesystem_cell(list, (int)i, 1, row->display_name) ||
            !set_filesystem_cell(list, (int)i, 2, (wchar_t *)lsm_windows_service_state(row->state)) ||
            !set_filesystem_cell(list, (int)i, 3, pid) ||
            !set_filesystem_cell(list, (int)i, 4, (wchar_t *)lsm_windows_service_start_type(row->start_type))) {
            okay = false;
            break;
        }
    }
    free(rows);
    if (!okay) (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    wchar_t status[160];
    if (okay) (void)swprintf(status, 160U, L"%zu native Windows services", count);
    else lstrcpyW(status, L"Services - unable to display complete inventory");
    set_status(state, status);
}

/* The selected SCM key is copied before showing the popup: a timer may
 * refresh the list while the native menu runs its nested message loop. */
static void windows_service_menu(LsmWindowsUiState *state, int row, POINT point)
{
    if (!state || row < 0 || !state->services_list) return;
    wchar_t name[257] = L"";
    LVITEMW item = {0};
    item.pszText = name;
    item.cchTextMax = 257;
    if (!SendMessageW(state->services_list, LVM_GETITEMTEXTW,
                       (WPARAM)row, (LPARAM)&item) || !name[0]) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    static const wchar_t *const labels[] = {L"Start", L"Stop", L"Restart",
        L"Set automatic startup", L"Set manual startup", L"Disable startup"};
    for (unsigned i = 0U; i < 6U; ++i)
        AppendMenuW(menu, MF_STRING, (UINT_PTR)(1U + i), labels[i]);
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        point.x, point.y, 0, state->window, NULL);
    DestroyMenu(menu);
    if (command < 1U || command > 6U) return;
    wchar_t prompt[600];
    (void)swprintf(prompt, 600U, L"%ls: %ls?", labels[command - 1U], name);
    if (MessageBoxW(state->window, prompt, L"System Monitor",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
    if (!lsm_windows_service_action(name,
            (LsmWindowsServiceAction)(command - 1U), 10000U)) {
        const DWORD error = GetLastError();
        wchar_t detail[512] = L"";
        if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                            NULL, error, 0U, detail, 512U, NULL))
            (void)swprintf(detail, 512U, L"Native error %lu", (unsigned long)error);
        MessageBoxW(state->window, detail, L"Service operation failed",
                    MB_OK | MB_ICONERROR);
    }
    state->services_refresh_after = 0U;
    refresh_services(state);
}

static void ingest_app_history(LsmWindowsUiState *state,
                               const LsmProcessInfo *processes, size_t count)
{
    const time_t now = time(NULL);
    if (!state->app_history || now < 0) return;
    const ULONGLONG monotonic = GetTickCount64();
    if (!lsm_windows_history_ingest(state->app_history, processes, count,
                                    monotonic, (uint64_t)now)) return;
    if (state->app_history_persistent && monotonic >= state->history_save_after) {
        state->history_save_after = monotonic + 30000ULL;
        state->app_history_save_failed = !lsm_windows_history_save(state->app_history);
    }
}

static void refresh_processes(LsmWindowsUiState *state)
{
    if (!state || !state->process_list) return;
    if (!lsm_windows_process_runtime_available(&state->process_runtime)) {
        set_status(state, L"Processes backend unavailable");
        return;
    }

    lsm_windows_process_runtime_request(&state->process_runtime, LSM_PROCESS_SCAN_EXECUTABLE);
    LsmProcessInfo *processes = NULL;
    size_t count = 0U;
    if (!lsm_windows_process_runtime_take(&state->process_runtime, &processes, &count)) {
        if (state->process_count == 0U)
            set_status(state, L"Processes - refreshing in background");
        return;
    }

    ingest_app_history(state, processes, count);
    const LsmProcessInfo *previous = state->processes;
    const size_t previous_count = state->process_count;
    bool same_structure = state->process_list_current && previous_count == count;
    if (same_structure) {
        for (size_t index = 0U; index < count; index++) {
            if (previous[index].pid != processes[index].pid ||
                previous[index].instance_id != processes[index].instance_id) {
                same_structure = false;
                break;
            }
        }
    }

    SendMessageW(state->process_list, WM_SETREDRAW, FALSE, 0);
    if (!same_structure)
        SendMessageW(state->process_list, LVM_DELETEALLITEMS, 0, 0);

    bool list_changed = !same_structure;
    const size_t shown = count > (size_t)INT_MAX ? (size_t)INT_MAX : count;
    for (size_t index = 0U; index < shown; index++) {
        const LsmProcessInfo *process = &processes[index];
        const LsmProcessInfo *old_process =
            same_structure ? &previous[index] : NULL;
        wchar_t text[256];
        wchar_t old_text[256];

        if (!same_structure) {
            text_to_wide(
                process->name, text,
                sizeof(text) / sizeof(text[0]));
            if (!text[0]) lstrcpyW(text, L"-");

            LVITEMW item;
            ZeroMemory(&item, sizeof(item));
            item.mask = LVIF_TEXT | LVIF_PARAM;
            item.lParam = (LPARAM)index;
            item.iItem = (int)index;
            item.iSubItem = 0;
            item.pszText = text;
            const LRESULT inserted = SendMessageW(
                state->process_list, LVM_INSERTITEMW, 0, (LPARAM)&item);
            if (inserted < 0) continue;

            (void)swprintf(
                text, sizeof(text) / sizeof(text[0]),
                L"%llu", (unsigned long long)process->pid);
            list_view_set_text(
                state->process_list, (int)index, 1, text);

            text_to_wide(
                process->user, text,
                sizeof(text) / sizeof(text[0]));
            if (!text[0]) lstrcpyW(text, L"-");
            list_view_set_text(
                state->process_list, (int)index, 4, text);
        } else {
            if (strcmp(old_process->name, process->name) != 0) {
                text_to_wide(
                    process->name, text,
                    sizeof(text) / sizeof(text[0]));
                if (!text[0]) lstrcpyW(text, L"-");
                list_view_set_text(
                    state->process_list, (int)index, 0, text);
                list_changed = true;
            }
            if (strcmp(old_process->user, process->user) != 0) {
                text_to_wide(
                    process->user, text,
                    sizeof(text) / sizeof(text[0]));
                if (!text[0]) lstrcpyW(text, L"-");
                list_view_set_text(
                    state->process_list, (int)index, 4, text);
                list_changed = true;
            }
        }

        (void)swprintf(
            text, sizeof(text) / sizeof(text[0]),
            L"%.1f%%", process->cpu_percent);
        if (!same_structure) {
            list_view_set_text(state->process_list, (int)index, 2, text);
        } else {
            (void)swprintf(
                old_text, sizeof(old_text) / sizeof(old_text[0]),
                L"%.1f%%", old_process->cpu_percent);
            if (lstrcmpW(text, old_text) != 0) {
                list_view_set_text(
                    state->process_list, (int)index, 2, text);
                list_changed = true;
            }
        }

        (void)swprintf(
            text, sizeof(text) / sizeof(text[0]),
            L"%.1f%%", process->memory_percent);
        if (!same_structure) {
            list_view_set_text(state->process_list, (int)index, 3, text);
        } else {
            (void)swprintf(
                old_text, sizeof(old_text) / sizeof(old_text[0]),
                L"%.1f%%", old_process->memory_percent);
            if (lstrcmpW(text, old_text) != 0) {
                list_view_set_text(
                    state->process_list, (int)index, 3, text);
                list_changed = true;
            }
        }

        if (!same_structure ||
            old_process->threads != process->threads) {
            (void)swprintf(
                text, sizeof(text) / sizeof(text[0]),
                L"%u", process->threads);
            list_view_set_text(
                state->process_list, (int)index, 5, text);
            list_changed = true;
        }
    }

    SendMessageW(state->process_list, WM_SETREDRAW, TRUE, 0);
    if (list_changed)
        InvalidateRect(state->process_list, NULL, TRUE);

    lsm_process_list_free(state->processes);
    state->processes = processes;
    state->process_count = count;
    state->process_list_current = true;

    wchar_t status[160];
    (void)swprintf(
        status, sizeof(status) / sizeof(status[0]),
        L"%zu Windows processes", count);
    set_status(state, status);
}

static bool detail_numeric_cell(HWND list, int row, int column,
                                bool available, uint64_t value)
{
    wchar_t text[64];
    if (!available) lstrcpyW(text, L"N/A");
    else (void)swprintf(text, sizeof(text) / sizeof(text[0]), L"%llu",
                       (unsigned long long)value);
    return set_filesystem_cell(list, row, column, text);
}

static bool append_details_row(HWND list, int row, const LsmProcessInfo *process)
{
    wchar_t text[LSM_PATH_LEN];
    text_to_wide(process->name, text, sizeof(text) / sizeof(text[0]));
    if (!text[0]) lstrcpyW(text, L"N/A");
    LVITEMW item = {0};
    item.mask = LVIF_TEXT | LVIF_PARAM;
    item.iItem = row;
    item.lParam = (LPARAM)row;
    item.pszText = text;
    if (SendMessageW(list, LVM_INSERTITEMW, 0, (LPARAM)&item) != row) return false;
    if (!detail_numeric_cell(list, row, 1, true, process->pid) ||
        !detail_numeric_cell(list, row, 2, true, process->ppid)) return false;
    text_to_wide(process->user, text, sizeof(text) / sizeof(text[0]));
    if (!text[0]) lstrcpyW(text, L"N/A");
    if (!set_filesystem_cell(list, row, 3, text) ||
        !detail_numeric_cell(list, row, 4, true, process->threads) ||
        !detail_numeric_cell(list, row, 5, process->handle_count_available,
                             process->handle_count) ||
        !detail_numeric_cell(list, row, 6, process->instance_id != 0U,
                             process->cpu_time_nanoseconds) ||
        !detail_numeric_cell(list, row, 7, process->io_totals_available,
                             process->read_bytes) ||
        !detail_numeric_cell(list, row, 8, process->io_totals_available,
                             process->write_bytes)) return false;
    text_to_wide(process->executable, text, sizeof(text) / sizeof(text[0]));
    if (!text[0]) lstrcpyW(text, L"N/A");
    return set_filesystem_cell(list, row, 9, text);
}

static void refresh_details(LsmWindowsUiState *state)
{
    if (!state || !state->details_list) return;
    if (!lsm_windows_process_runtime_available(&state->process_runtime)) {
        set_status(state, L"Details backend unavailable");
        return;
    }
    lsm_windows_process_runtime_request(&state->process_runtime,
        LSM_PROCESS_SCAN_EXECUTABLE | LSM_PROCESS_SCAN_HANDLE_COUNT);
    LsmProcessInfo *processes = NULL;
    size_t count = 0U;
    if (!lsm_windows_process_runtime_take(&state->process_runtime, &processes, &count))
        return;
    ingest_app_history(state, processes, count);
    HWND list = state->details_list;
    LsmProcessId selected_pid = 0U;
    LsmProcessInstanceId selected_instance = 0U;
    if (state->process_list_current) {
        const int selected = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        if (selected >= 0) {
            LVITEMW item = {0};
            item.mask = LVIF_PARAM;
            item.iItem = selected;
            if (SendMessageW(list, LVM_GETITEMW, 0, (LPARAM)&item) &&
                item.lParam >= 0 && (size_t)item.lParam < state->process_count) {
                selected_pid = state->processes[item.lParam].pid;
                selected_instance = state->processes[item.lParam].instance_id;
            }
        }
    }
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    bool okay = count <= (size_t)INT_MAX;
    for (size_t index = 0U; okay && index < count; ++index) {
        okay = append_details_row(list, (int)index, &processes[index]);
        if (okay && selected_instance != 0U &&
            processes[index].pid == selected_pid &&
            processes[index].instance_id == selected_instance)
            ListView_SetItemState(list, (int)index, LVIS_SELECTED | LVIS_FOCUSED,
                                 LVIS_SELECTED | LVIS_FOCUSED);
    }
    if (!okay) (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    lsm_process_list_free(state->processes);
    state->processes = processes;
    state->process_count = count;
    state->process_list_current = okay;
    if (!okay) {
        set_status(state, L"Details - unable to display complete process inventory");
        return;
    }
    wchar_t status[128];
    (void)swprintf(status, sizeof(status) / sizeof(status[0]),
                   L"%zu native process detail records", count);
    set_status(state, status);
}

static void refresh_overview_processes(LsmWindowsUiState *state)
{
    if (!state || !lsm_windows_process_runtime_available(&state->process_runtime)) return;
    lsm_windows_process_runtime_request(&state->process_runtime, LSM_PROCESS_SCAN_EXECUTABLE);

    LsmProcessInfo *processes = NULL;
    size_t count = 0U;
    if (!lsm_windows_process_runtime_take(&state->process_runtime, &processes, &count)) return;
    ingest_app_history(state, processes, count);

    lsm_process_list_free(state->processes);
    state->processes = processes;
    state->process_count = count;
    state->process_list_current = false;
}

static void refresh_app_history(LsmWindowsUiState *state)
{
    size_t count = 0;
    const LsmWindowsHistoryRow *rows = lsm_windows_history_rows(state->app_history, &count);
    HWND list = state->app_history_list;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    bool okay = rows != NULL;
    for (size_t i = 0; okay && i < count; ++i) {
        wchar_t text[LSM_PATH_LEN];
        text_to_wide(rows[i].name, text, LSM_PATH_LEN);
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = (int)i;
        item.pszText = text;
        okay = SendMessageW(list, LVM_INSERTITEMW, 0, (LPARAM)&item) == (LRESULT)i;
        text_to_wide(rows[i].user, text, LSM_PATH_LEN);
        okay = okay && set_filesystem_cell(list, (int)i, 1, text);
        (void)swprintf(text, LSM_PATH_LEN, L"%.3f", (double)rows[i].cpu_ns / 1e9);
        okay = okay && set_filesystem_cell(list, (int)i, 2, text);
        (void)swprintf(text, LSM_PATH_LEN, L"%.3f", (double)rows[i].active_ms / 1000.0);
        okay = okay && set_filesystem_cell(list, (int)i, 3, text) &&
            detail_numeric_cell(list, (int)i, 4, true, rows[i].read_bytes) &&
            detail_numeric_cell(list, (int)i, 5, true, rows[i].write_bytes) &&
            detail_numeric_cell(list, (int)i, 6, true, rows[i].peak_rss);
        text_to_wide(rows[i].executable, text, LSM_PATH_LEN);
        okay = okay && set_filesystem_cell(list, (int)i, 7, text);
    }
    if (!okay) (void)SendMessageW(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    if (!okay) set_status(state, L"App History - display unavailable");
    else if (lsm_windows_history_limited(state->app_history))
        set_status(state, L"App History - capacity reached; new identities not retained");
    else if (!state->app_history_persistent || state->app_history_save_failed)
        set_status(state, L"App History - persistence unavailable; observed in-memory history");
    else set_status(state, L"App History - observed application resource usage");
}

static void set_performance_status(LsmWindowsUiState *state)
{
    if (!state) return;
    wchar_t resource[64];
    wchar_t status[128];
    text_to_wide(
        lsm_performance_page_title(state->active_performance_item),
        resource, sizeof(resource) / sizeof(resource[0]));
    if (state->active_performance_item == LSM_PAGE_DISK ||
        state->active_performance_item == LSM_PAGE_NETWORK ||
        state->active_performance_item == LSM_PAGE_GPU) {
        (void)swprintf(
            status, sizeof(status) / sizeof(status[0]),
            L"Performance - %ls %zu",
            resource, state->active_performance_index);
    } else {
        (void)swprintf(
            status, sizeof(status) / sizeof(status[0]),
            L"Performance - %ls", resource);
    }
    set_status(state, status);
}

static void validate_performance_selection(LsmWindowsUiState *state)
{
    if (!state || !state->monitor_ready) return;

    bool available = true;
    switch (state->active_performance_item) {
        case LSM_PAGE_DISK:
            available =
                state->active_performance_index < state->monitor.disk_count;
            break;
        case LSM_PAGE_NETWORK:
            available =
                state->active_performance_index < state->monitor.net_count;
            break;
        case LSM_PAGE_GPU:
            available =
                state->active_performance_index < state->monitor.gpu_count;
            break;
        case LSM_PAGE_CPU:
        case LSM_PAGE_MEMORY:
            state->active_performance_index = 0U;
            break;
        default:
            available = false;
            break;
    }

    if (!available) {
        state->active_performance_item = LSM_PAGE_CPU;
        state->active_performance_index = 0U;
    }
}

static void initialise_monitor_backend(LsmWindowsUiState *state)
{
    if (!state || state->monitor_initialised) return;

    state->monitor_initialised = true;
    state->monitor_ready = lsm_monitor_platform_init(&state->monitor);
    if (!state->monitor_ready) {
        set_status(state, L"Performance backend unavailable");
        return;
    }
    (void)record_completed_monitor_sample(state);
}

static void initialise_process_backend(LsmWindowsUiState *state)
{
    if (!state) return;
    LsmWindowsProcessRuntime *runtime = &state->process_runtime;
    if (lsm_windows_process_runtime_available(runtime)) return;

    /* A worker that outlived bounded cancellation still owns its storage.
     * Never attempt to reuse it; ordinary startup and worker-exit failures
     * may be retried on the UI timer without blocking the presentation. */
    if (lsm_windows_process_runtime_abandoned(runtime)) {
        set_status(state, L"Processes backend unavailable");
        return;
    }

    const ULONGLONG now = GetTickCount64();
    if (now < state->process_retry_after_ms) return;
    state->process_retry_after_ms = now + 5000ULL;
    if (!lsm_windows_process_runtime_start(runtime))
        set_status(state, L"Processes backend unavailable");
}

static void refresh_active_page(LsmWindowsUiState *state)
{
    if (!state) return;

    /* Monitoring continues regardless of the visible page. Overview history
     * therefore represents elapsed system activity rather than tab dwell time. */
    initialise_monitor_backend(state);
    if (state->monitor_ready &&
        lsm_monitor_platform_update(&state->monitor))
        (void)record_completed_monitor_sample(state);

    initialise_process_backend(state);
    if (state->active_page != LSM_TAB_PROCESSES && state->active_page != LSM_TAB_DETAILS)
        refresh_overview_processes(state);

    if (state->active_page == LSM_TAB_PERFORMANCE) {
        if (state->monitor_ready)
            validate_performance_selection(state);
        set_performance_status(state);
    } else if (state->active_page == LSM_TAB_PROCESSES) {
        initialise_process_backend(state);
        refresh_processes(state);
    } else if (state->active_page == LSM_TAB_DETAILS) {
        initialise_process_backend(state);
        refresh_details(state);
    } else if (state->active_page == LSM_TAB_OVERVIEW) {
        set_status(state, L"Overview - completed system samples");
    } else if (state->active_page == LSM_TAB_APP_HISTORY) {
        refresh_app_history(state);
    } else if (state->active_page == LSM_TAB_FILESYSTEMS) {
        refresh_filesystems(state);
    } else if (state->active_page == LSM_TAB_SERVICES) {
        refresh_services(state);
    } else if (state->active_page == LSM_TAB_USERS) {
        refresh_users(state);
    } else if (state->active_page == LSM_TAB_STARTUP) {
        refresh_startup(state);
    }
    InvalidateRect(state->window, NULL, FALSE);
}

static void show_page(LsmWindowsUiState *state, LsmTabIndex page)
{
    if (!state || page < LSM_TAB_PERFORMANCE ||
        page >= LSM_TAB_COUNT)
        return;

    if (state->active_page != page &&
        (page == LSM_TAB_DETAILS || page == LSM_TAB_PROCESSES)) {
        state->process_list_current = false;
        HWND target = page == LSM_TAB_DETAILS ? state->details_list : state->process_list;
        if (target) (void)SendMessageW(target, LVM_DELETEALLITEMS, 0, 0);
    }
    state->active_page = page;
    update_process_visibility(state);
    layout_process_list(state);

    if (page == LSM_TAB_PERFORMANCE) {
        set_status(state, L"Performance - CPU");
        refresh_active_page(state);
    } else if (page == LSM_TAB_PROCESSES) {
        set_status(state, L"Processes - starting native backend");
        refresh_active_page(state);
    } else if (page == LSM_TAB_DETAILS) {
        set_status(state, L"Details - starting native backend");
        refresh_active_page(state);
    } else if (page == LSM_TAB_OVERVIEW) {
        set_status(state, L"Overview - starting native backends");
        refresh_active_page(state);
    } else if (page == LSM_TAB_APP_HISTORY) {
        refresh_active_page(state);
    } else if (page == LSM_TAB_STARTUP) {
        state->startup_refresh_after = 0U;
        refresh_active_page(state);
    } else if (page == LSM_TAB_USERS) {
        state->users_refresh_after = 0U;
        refresh_active_page(state);
    } else if (page == LSM_TAB_SERVICES) {
        state->services_refresh_after = 0U;
        refresh_active_page(state);
    } else if (page == LSM_TAB_FILESYSTEMS) {
        state->filesystem_generation = 0U;
        set_status(state, L"File Systems - waiting for native volume snapshot");
        refresh_active_page(state);
    } else {
        wchar_t page_title[64];
        wchar_t message[160];
        text_to_wide(
            lsm_tab_label(page),
            page_title, sizeof(page_title) / sizeof(page_title[0]));
        (void)swprintf(
            message, sizeof(message) / sizeof(message[0]),
            L"%ls - Windows backend not implemented yet",
            page_title);
        set_status(state, message);
    }

    InvalidateRect(state->window, NULL, FALSE);
}


static bool navigate_overview_card(
    LsmWindowsUiState *state, LsmOverviewMetric metric)
{
    if (!state || !state->overview_history) return false;
    LsmOverviewSample sample;
    if (!lsm_overview_history_latest(
            state->overview_history, &sample) || sample.gap)
        return false;

    LsmPageType type = LSM_PAGE_CPU;
    size_t index = 0U;
    switch (metric) {
        case LSM_OVERVIEW_CPU:
        case LSM_OVERVIEW_CPU_PRESSURE:
            type = LSM_PAGE_CPU;
            break;
        case LSM_OVERVIEW_MEMORY:
        case LSM_OVERVIEW_MEMORY_PRESSURE:
            type = LSM_PAGE_MEMORY;
            break;
        case LSM_OVERVIEW_DISK:
        case LSM_OVERVIEW_IO_PRESSURE:
            type = LSM_PAGE_DISK;
            index = lsm_overview_resolve_disk(
                &state->monitor, &sample);
            if (index == SIZE_MAX) return false;
            break;
        case LSM_OVERVIEW_NETWORK:
            type = LSM_PAGE_NETWORK;
            index = lsm_overview_resolve_network(
                &state->monitor, &sample);
            if (index == SIZE_MAX) return false;
            break;
        case LSM_OVERVIEW_GPU:
            type = LSM_PAGE_GPU;
            index = lsm_overview_resolve_gpu(
                &state->monitor, &sample);
            if (index == SIZE_MAX) return false;
            break;
        case LSM_OVERVIEW_TEMPERATURE:
            if (sample.temperature_source ==
                LSM_OVERVIEW_TEMPERATURE_CPU) {
                type = LSM_PAGE_CPU;
            } else if (sample.temperature_source ==
                       LSM_OVERVIEW_TEMPERATURE_GPU) {
                type = LSM_PAGE_GPU;
                for (size_t gpu = 0U;
                     gpu < state->monitor.gpu_count; gpu++) {
                    const char *identity =
                        state->monitor.gpus[gpu].platform_identity[0]
                            ? state->monitor.gpus[gpu].platform_identity
                            : state->monitor.gpus[gpu].display_identifier;
                    if (sample.temperature_identity[0] &&
                        strcmp(
                            sample.temperature_identity,
                            identity) == 0) {
                        index = gpu;
                        goto temperature_resolved;
                    }
                }
                return false;
temperature_resolved:
                ;
            } else {
                return false;
            }
            break;
        case LSM_OVERVIEW_METRIC_COUNT:
            return false;
    }

    state->active_performance_item = type;
    state->active_performance_index = index;
    show_page(state, LSM_TAB_PERFORMANCE);
    return true;
}

static void show_file_menu(LsmWindowsUiState *state)
{
    if (!state || !state->window) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, LSM_WINDOWS_ID_EXIT, L"E&xit");
    POINT point = {
        state->file_menu_rect.left,
        state->file_menu_rect.bottom
    };
    ClientToScreen(state->window, &point);
    TrackPopupMenu(
        menu, TPM_LEFTALIGN | TPM_TOPALIGN,
        point.x, point.y, 0, state->window, NULL);
    DestroyMenu(menu);
}

static void show_view_menu(LsmWindowsUiState *state)
{
    if (!state || !state->window) return;

    HMENU menu = CreatePopupMenu();
    HMENU theme = CreatePopupMenu();
    if (!menu || !theme) {
        if (theme) DestroyMenu(theme);
        if (menu) DestroyMenu(menu);
        return;
    }

    AppendMenuW(
        theme,
        MF_STRING |
            (state->theme.mode == INFILTRATR_THEME_SYSTEM
                ? MF_CHECKED : MF_UNCHECKED),
        LSM_WINDOWS_ID_THEME_SYSTEM, L"Follow system");
    AppendMenuW(
        theme,
        MF_STRING |
            (state->theme.mode == INFILTRATR_THEME_DAY
                ? MF_CHECKED : MF_UNCHECKED),
        LSM_WINDOWS_ID_THEME_DAY, L"Day");
    AppendMenuW(
        theme,
        MF_STRING |
            (state->theme.mode == INFILTRATR_THEME_NIGHT
                ? MF_CHECKED : MF_UNCHECKED),
        LSM_WINDOWS_ID_THEME_NIGHT, L"Night");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)theme, L"Theme");

    POINT point = {
        state->view_menu_rect.left,
        state->view_menu_rect.bottom
    };
    ClientToScreen(state->window, &point);
    TrackPopupMenu(
        menu, TPM_LEFTALIGN | TPM_TOPALIGN,
        point.x, point.y, 0, state->window, NULL);
    DestroyMenu(menu);
}

static void show_help_menu(LsmWindowsUiState *state)
{
    if (!state || !state->window) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, LSM_WINDOWS_ID_ABOUT, L"&About");
    POINT point = {
        state->help_menu_rect.left,
        state->help_menu_rect.bottom
    };
    ClientToScreen(state->window, &point);
    TrackPopupMenu(
        menu, TPM_LEFTALIGN | TPM_TOPALIGN,
        point.x, point.y, 0, state->window, NULL);
    DestroyMenu(menu);
}

static void destroy_state(LsmWindowsUiState *state)
{
    if (!state) return;

    if (state->window) KillTimer(state->window, LSM_WINDOWS_TIMER_ID);
    const bool process_worker_stopped = lsm_windows_process_runtime_stop(&state->process_runtime);
    lsm_process_list_free(state->processes);
    state->processes = NULL;
    state->process_count = 0U;

    (void)process_worker_stopped;
    if (state->app_history_persistent) (void)lsm_windows_history_save(state->app_history);
    lsm_windows_history_close(state->app_history);
    state->app_history = NULL;
    lsm_overview_history_destroy(state->overview_history);
    state->overview_history = NULL;

    if (state->monitor_ready)
        lsm_monitor_platform_destroy(&state->monitor);
    state->monitor_ready = false;
    state->monitor_initialised = false;

    if (state->body_font) DeleteObject(state->body_font);
    if (state->body_bold_font) DeleteObject(state->body_bold_font);
    if (state->caption_font) DeleteObject(state->caption_font);
    if (state->rail_value_font) DeleteObject(state->rail_value_font);
    if (state->title_font) DeleteObject(state->title_font);
    if (state->heading_font) DeleteObject(state->heading_font);
    if (state->metric_font) DeleteObject(state->metric_font);

    if (state->backbuffer_dc && state->backbuffer_previous)
        (void)SelectObject(
            state->backbuffer_dc, state->backbuffer_previous);
    if (state->backbuffer_bitmap)
        DeleteObject(state->backbuffer_bitmap);
    if (state->backbuffer_dc)
        DeleteDC(state->backbuffer_dc);
    state->backbuffer_dc = NULL;
    state->backbuffer_bitmap = NULL;
    state->backbuffer_previous = NULL;
    state->backbuffer_width = 0;
    state->backbuffer_height = 0;

    state->body_font = NULL;
    state->body_bold_font = NULL;
    state->caption_font = NULL;
    state->rail_value_font = NULL;
    state->title_font = NULL;
    state->heading_font = NULL;
    state->metric_font = NULL;
    remove_font_resources(state);
}

static void apply_titlebar_theme(LsmWindowsUiState *state)
{
    if (!state || !state->window) return;
    const BOOL enabled = lsm_windows_theme_is_dark(&state->theme) ? TRUE : FALSE;
    (void)DwmSetWindowAttribute(
        state->window, 20U,
        &enabled, sizeof(enabled));
}

/* Capture the selected instance before entering the nested menu/confirmation
 * message loop, which may deliver another asynchronous refresh. */
static void windows_process_menu(LsmWindowsUiState *state, HWND list,
                                 int row, POINT point)
{
    if (!state || row < 0 || !list || !state->process_list_current) return;
    LVITEMW item = {0};
    item.mask = LVIF_PARAM;
    item.iItem = row;
    if (!SendMessageW(list, LVM_GETITEMW, 0, (LPARAM)&item) ||
        item.lParam < 0 || (size_t)item.lParam >= state->process_count)
        return;
    const LsmProcessInfo *process = &state->processes[(size_t)item.lParam];
    const LsmProcessId pid = process->pid;
    const LsmProcessInstanceId instance_id = process->instance_id;
    if (pid == 0U || instance_id == 0U) return;

    HMENU menu = CreatePopupMenu();
    HMENU priority = CreatePopupMenu();
    if (!menu || !priority) {
        if (menu) DestroyMenu(menu);
        if (priority) DestroyMenu(priority);
        return;
    }
    static const wchar_t *const labels[] = {
        L"High", L"Above normal", L"Normal", L"Below normal", L"Low"
    };
    for (size_t i = 0U; i < sizeof(labels) / sizeof(labels[0]); i++)
        AppendMenuW(priority, MF_STRING, (UINT_PTR)(100U + i), labels[i]);
    if (!AppendMenuW(menu, MF_POPUP, (UINT_PTR)priority, L"Set priority")) {
        DestroyMenu(priority);
        DestroyMenu(menu);
        return;
    }
    AppendMenuW(menu, MF_STRING, 204U, L"Enable CPU efficiency mode");
    AppendMenuW(menu, MF_STRING, 205U, L"Restore CPU efficiency policy");
    AppendMenuW(menu, MF_STRING, 202U, L"Suspend process");
    AppendMenuW(menu, MF_STRING, 203U, L"Resume process");
    AppendMenuW(menu, MF_STRING, 201U, L"Request application close");
    AppendMenuW(menu, MF_STRING, 200U, L"Force end process...");
    AppendMenuW(menu, MF_SEPARATOR, 0U, NULL);
    AppendMenuW(menu, MF_STRING, 212U, L"Suspend process tree");
    AppendMenuW(menu, MF_STRING, 213U, L"Resume process tree");
    AppendMenuW(menu, MF_STRING, 211U, L"Request application tree close");
    AppendMenuW(menu, MF_STRING, 210U, L"Force end process tree...");
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        point.x, point.y, 0, state->window, NULL);
    DestroyMenu(menu);
    if (command == 0U) return;
    bool okay = false;
    if (command >= 100U && command < 105U) {
        okay = lsm_process_set_priority(pid, instance_id,
            (LsmProcessPriority)(command - 100U));
    } else if (command == 204U || command == 205U) {
        okay = lsm_process_set_efficiency(pid, instance_id, command == 204U);
    } else if (command == 202U || command == 203U) {
        okay = lsm_process_control(pid, instance_id,
            command == 202U ? LSM_PROCESS_CONTROL_SUSPEND : LSM_PROCESS_CONTROL_RESUME);
    } else if (command == 201U) {
        okay = lsm_process_control(pid, instance_id, LSM_PROCESS_CONTROL_TERMINATE);
    } else if (command == 212U || command == 213U) {
        okay = lsm_process_control_tree(pid, instance_id,
            command == 212U ? LSM_PROCESS_CONTROL_SUSPEND : LSM_PROCESS_CONTROL_RESUME);
    } else if (command == 211U) {
        okay = lsm_process_control_tree(pid, instance_id, LSM_PROCESS_CONTROL_TERMINATE);
    } else if (command == 200U || command == 210U) {
        wchar_t prompt[160];
        (void)swprintf(prompt, sizeof(prompt) / sizeof(prompt[0]),
            L"Force end PID %llu%ls? Unsaved work may be lost.",
            (unsigned long long)pid, command == 210U ? L" and descendants" : L"");
        if (MessageBoxW(state->window, prompt, L"System Monitor",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            return;
        okay = command == 210U
            ? lsm_process_control_tree(pid, instance_id, LSM_PROCESS_CONTROL_FORCE_TERMINATE)
            : lsm_process_control(pid, instance_id, LSM_PROCESS_CONTROL_FORCE_TERMINATE);
    } else {
        return;
    }
    if (!okay) {
        char error[256];
        wchar_t message[256];
        lsm_process_error_message(error, sizeof(error));
        text_to_wide(error, message, sizeof(message) / sizeof(message[0]));
        MessageBoxW(state->window, message, L"Process operation failed",
                    MB_OK | MB_ICONERROR);
    }
    lsm_windows_process_runtime_request(&state->process_runtime,
                                        LSM_PROCESS_SCAN_NONE);
}

static LRESULT CALLBACK lsm_windows_window_proc(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    LsmWindowsUiState *state = window_state(window);

    switch (message) {
        case WM_NCCREATE: {
            CREATESTRUCTW *creation = (CREATESTRUCTW *)lparam;
            state = (LsmWindowsUiState *)creation->lpCreateParams;
            if (!state) return FALSE;
            state->window = window;
            SetWindowLongPtrW(
                window, GWLP_USERDATA, (LONG_PTR)state);
            return TRUE;
        }

        case WM_CREATE:
            if (!state) return -1;
            if (!lsm_windows_theme_load(&state->theme)) {
                if (state->startup_smoke)
                    write_startup_smoke_status("theme_contract_failed\n");
                return -1;
            }
            if (!install_embedded_typography(state)) {
                if (state->startup_smoke)
                    write_startup_smoke_status("install_fonts_failed\n");
                return -1;
            }
            if (!create_fonts(state)) {
                if (state->startup_smoke)
                    write_startup_smoke_status("create_fonts_failed\n");
                return -1;
            }
            if (!create_children(state)) {
                if (state->startup_smoke)
                    write_startup_smoke_status("create_children_failed\n");
                return -1;
            }
            apply_process_list_theme(state);
            apply_titlebar_theme(state);
            state->active_page = LSM_TAB_PERFORMANCE;
            state->active_performance_item =
                LSM_PAGE_CPU;
            state->active_performance_index = 0U;
            state->performance_scroll_y = 0;
            state->hovered_tab = -1;
            state->hovered_performance_item = -1;
            state->hovered_menu = -1;
            set_status(state, L"Performance - starting native backend");
            update_process_visibility(state);
            SetTimer(
                window, LSM_WINDOWS_TIMER_ID,
                LSM_WINDOWS_REFRESH_MS, NULL);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT paint;
            HDC dc = BeginPaint(window, &paint);
            paint_window(state, dc);
            EndPaint(window, &paint);
            return 0;
        }

        case WM_SIZE:
            layout_process_list(state);
            InvalidateRect(window, NULL, FALSE);
            return 0;

        case WM_CONTEXTMENU: {
            if (!state || (state->active_page != LSM_TAB_PROCESSES &&
                           state->active_page != LSM_TAB_DETAILS &&
                           state->active_page != LSM_TAB_SERVICES)) break;
            HWND active_list = state->active_page == LSM_TAB_SERVICES
                ? state->services_list : state->active_page == LSM_TAB_DETAILS
                ? state->details_list : state->process_list;
            if ((HWND)wparam != active_list || !active_list) break;
            POINT point = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            int row = -1;
            if (point.x == -1 && point.y == -1) {
                row = ListView_GetNextItem(active_list, -1, LVNI_SELECTED);
                RECT bounds;
                if (row >= 0 && ListView_GetItemRect(active_list, row,
                                                    &bounds, LVIR_BOUNDS)) {
                    point.x = bounds.left;
                    point.y = bounds.bottom;
                    ClientToScreen(active_list, &point);
                }
            } else {
                LVHITTESTINFO hit = {0};
                hit.pt = point;
                ScreenToClient(active_list, &hit.pt);
                row = ListView_HitTest(active_list, &hit);
            }
            if (state->active_page == LSM_TAB_SERVICES)
                windows_service_menu(state, row, point);
            else windows_process_menu(state, active_list, row, point);
            return 0;
        }

        case WM_NOTIFY: {
            if (!state || !state->process_list) break;
            NMHDR *header = (NMHDR *)lparam;
            if (!header || header->code != NM_CUSTOMDRAW) break;

            if (header->hwndFrom == state->process_list ||
                header->hwndFrom == state->filesystem_list ||
                header->hwndFrom == state->details_list ||
                header->hwndFrom == state->services_list ||
                header->hwndFrom == state->users_list ||
                header->hwndFrom == state->startup_list ||
                header->hwndFrom == state->app_history_list) {
                NMLVCUSTOMDRAW *custom = (NMLVCUSTOMDRAW *)lparam;
                if (custom->nmcd.dwDrawStage == CDDS_PREPAINT)
                    return CDRF_NOTIFYITEMDRAW;
                if (custom->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                    const int row = (int)custom->nmcd.dwItemSpec;
                    const UINT selected = ListView_GetItemState(
                        header->hwndFrom, row, LVIS_SELECTED);
                    custom->clrText = selected
                        ? state->theme.palette.title : state->theme.palette.text;
                    custom->clrTextBk = selected
                        ? state->theme.palette.selection : state->theme.palette.input;
                    return CDRF_NEWFONT;
                }
            }

            HWND list_header = ListView_GetHeader(state->process_list);
            HWND filesystem_header = state->filesystem_list
                ? ListView_GetHeader(state->filesystem_list) : NULL;
            if (header->hwndFrom == filesystem_header)
                list_header = filesystem_header;
            HWND details_header = state->details_list
                ? ListView_GetHeader(state->details_list) : NULL;
            if (header->hwndFrom == details_header)
                list_header = details_header;
            HWND services_header = state->services_list
                ? ListView_GetHeader(state->services_list) : NULL;
            if (header->hwndFrom == services_header) list_header = services_header;
            HWND users_header = state->users_list ? ListView_GetHeader(state->users_list) : NULL;
            if (header->hwndFrom == users_header) list_header = users_header;
            HWND startup_header = state->startup_list ? ListView_GetHeader(state->startup_list) : NULL;
            if (header->hwndFrom == startup_header) list_header = startup_header;
            HWND history_header = state->app_history_list ? ListView_GetHeader(state->app_history_list) : NULL;
            if (header->hwndFrom == history_header) list_header = history_header;
            if (header->hwndFrom == list_header) {
                NMCUSTOMDRAW *custom = (NMCUSTOMDRAW *)lparam;
                if (custom->dwDrawStage == CDDS_PREPAINT)
                    return CDRF_NOTIFYITEMDRAW;
                if (custom->dwDrawStage == CDDS_ITEMPREPAINT) {
                    wchar_t text_buffer[128] = L"";
                    HDITEMW item;
                    ZeroMemory(&item, sizeof(item));
                    item.mask = HDI_TEXT;
                    item.pszText = text_buffer;
                    item.cchTextMax =
                        (int)(sizeof(text_buffer) / sizeof(text_buffer[0]));
                    (void)SendMessageW(
                        list_header, HDM_GETITEMW,
                        custom->dwItemSpec, (LPARAM)&item);

                    fill_solid(
                        custom->hdc, &custom->rc,
                        state->theme.palette.panel);
                    RECT text_rect = custom->rc;
                    text_rect.left += 9;
                    text_rect.right -= 7;
                    draw_text(
                        custom->hdc, text_buffer, text_rect,
                        state->body_bold_font, state->theme.palette.summary,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                        DT_END_ELLIPSIS);
                    RECT bottom = {
                        custom->rc.left, custom->rc.bottom - 1,
                        custom->rc.right, custom->rc.bottom
                    };
                    fill_solid(
                        custom->hdc, &bottom,
                        state->theme.palette.border);
                    return CDRF_SKIPDEFAULT;
                }
            }
            break;
        }

        case WM_GETMINMAXINFO: {
            MINMAXINFO *limits = (MINMAXINFO *)lparam;
            LONG minimum_width = 760;
            LONG minimum_height = 560;
            RECT workarea;
            if (SystemParametersInfoW(
                    SPI_GETWORKAREA, 0U, &workarea, 0U)) {
                const LONG available_width =
                    workarea.right - workarea.left;
                const LONG available_height =
                    workarea.bottom - workarea.top;
                if (available_width > 64 &&
                    minimum_width > available_width - 32)
                    minimum_width = available_width - 32;
                if (available_height > 96 &&
                    minimum_height > available_height - 64)
                    minimum_height = available_height - 64;
            }
            limits->ptMinTrackSize.x = minimum_width;
            limits->ptMinTrackSize.y = minimum_height;
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!state) break;
            if (!state->tracking_mouse_leave) {
                TRACKMOUSEEVENT tracking;
                ZeroMemory(&tracking, sizeof(tracking));
                tracking.cbSize = sizeof(tracking);
                tracking.dwFlags = TME_LEAVE;
                tracking.hwndTrack = window;
                if (TrackMouseEvent(&tracking))
                    state->tracking_mouse_leave = true;
            }

            POINT point = {
                GET_X_LPARAM(lparam),
                GET_Y_LPARAM(lparam)
            };
            int hovered_menu = -1;
            if (PtInRect(&state->file_menu_rect, point)) hovered_menu = 0;
            else if (PtInRect(&state->view_menu_rect, point)) hovered_menu = 1;
            else if (PtInRect(&state->help_menu_rect, point)) hovered_menu = 2;

            int hovered_tab = -1;
            for (int index = 0; index < LSM_TAB_COUNT; index++) {
                if (PtInRect(&state->page_tabs[index], point)) {
                    hovered_tab = index;
                    break;
                }
            }

            int hovered_overview = -1;
            if (state->active_page == LSM_TAB_OVERVIEW) {
                for (size_t index = 0U;
                     index < LSM_OVERVIEW_METRIC_COUNT; index++) {
                    if (PtInRect(&state->overview_cards[index], point)) {
                        hovered_overview = (int)index;
                        break;
                    }
                }
            }

            int hovered_performance = -1;
            if (state->active_page == LSM_TAB_PERFORMANCE) {
                for (size_t index = 0U;
                     index < state->performance_item_count; index++) {
                    if (PtInRect(
                            &state->performance_items[index].rect, point)) {
                        hovered_performance = (int)index;
                        break;
                    }
                }
            }

            if (hovered_menu != state->hovered_menu ||
                hovered_tab != state->hovered_tab ||
                hovered_performance != state->hovered_performance_item ||
                hovered_overview != state->hovered_overview_item) {
                state->hovered_menu = hovered_menu;
                state->hovered_tab = hovered_tab;
                state->hovered_performance_item = hovered_performance;
                state->hovered_overview_item = hovered_overview;
                InvalidateRect(window, NULL, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (state) {
                state->tracking_mouse_leave = false;
                state->hovered_menu = -1;
                state->hovered_tab = -1;
                state->hovered_performance_item = -1;
                state->hovered_overview_item = -1;
                InvalidateRect(window, NULL, FALSE);
            }
            return 0;

        case WM_MOUSEWHEEL:
            if (state &&
                state->active_page == LSM_TAB_PERFORMANCE) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
                if (delta != 0) {
                    state->performance_scroll_y -=
                        (delta / WHEEL_DELTA) *
                        performance_item_stride(state);
                    if (state->performance_scroll_y < 0)
                        state->performance_scroll_y = 0;
                    InvalidateRect(window, NULL, FALSE);
                }
                return 0;
            }
            break;

        case WM_LBUTTONUP: {
            if (!state) break;
            POINT point = {
                GET_X_LPARAM(lparam),
                GET_Y_LPARAM(lparam)
            };
            if (PtInRect(&state->file_menu_rect, point)) {
                show_file_menu(state);
                return 0;
            }
            if (PtInRect(&state->view_menu_rect, point)) {
                show_view_menu(state);
                return 0;
            }
            if (PtInRect(&state->help_menu_rect, point)) {
                show_help_menu(state);
                return 0;
            }

            for (int index = 0;
                 index < LSM_TAB_COUNT; index++) {
                if (PtInRect(&state->page_tabs[index], point)) {
                    show_page(state, (LsmTabIndex)index);
                    return 0;
                }
            }

            if (state->active_page == LSM_TAB_OVERVIEW) {
                for (size_t index = 0U;
                     index < LSM_OVERVIEW_METRIC_COUNT; index++) {
                    if (PtInRect(&state->overview_cards[index], point) &&
                        navigate_overview_card(
                            state, (LsmOverviewMetric)index))
                        return 0;
                }
            }

            if (state->active_page ==
                LSM_TAB_PERFORMANCE) {
                for (size_t index = 0U;
                     index < state->performance_item_count;
                     index++) {
                    const LsmWindowsPerformanceItem *item =
                        &state->performance_items[index];
                    if (PtInRect(&item->rect, point)) {
                        state->active_performance_item = item->type;
                        state->active_performance_index = item->index;
                        set_performance_status(state);
                        InvalidateRect(window, NULL, FALSE);
                        return 0;
                    }
                }
            }
            break;
        }

        case WM_COMMAND:
            if (LOWORD(wparam) >= LSM_WINDOWS_ID_THEME_SYSTEM &&
                LOWORD(wparam) <= LSM_WINDOWS_ID_THEME_NIGHT) {
                state->theme.mode = (InfiltratrThemeMode)(
                    LOWORD(wparam) - LSM_WINDOWS_ID_THEME_SYSTEM);
                if (!lsm_windows_theme_resolve(&state->theme)) return 0;
                lsm_windows_theme_save(&state->theme);
                apply_process_list_theme(state);
                apply_titlebar_theme(state);
                RedrawWindow(
                    window, NULL, NULL,
                    RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
                return 0;
            }
            if (LOWORD(wparam) == LSM_WINDOWS_ID_EXIT) {
                DestroyWindow(window);
                return 0;
            }
            if (LOWORD(wparam) == LSM_WINDOWS_ID_ABOUT) {
                show_about_window(state);
                return 0;
            }
            break;

        case LSM_WINDOWS_MESSAGE_START_BACKEND:
            refresh_active_page(state);
            return 0;

        case WM_SETTINGCHANGE:
            if (state &&
                state->theme.mode == INFILTRATR_THEME_SYSTEM) {
                if (!lsm_windows_theme_resolve(&state->theme)) break;
                apply_process_list_theme(state);
                apply_titlebar_theme(state);
                RedrawWindow(
                    window, NULL, NULL,
                    RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
            }
            break;

        case WM_TIMER:
            if (wparam == LSM_WINDOWS_TIMER_ID) {
                refresh_active_page(state);
                return 0;
            }
            break;

        case WM_DESTROY:
            destroy_state(state);
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(window, message, wparam, lparam);
}

/* Drive the actual product page against the native system-volume oracle.
 * No fixture data is installed in the application's monitor snapshot. */
static bool qualify_filesystem_page(LsmWindowsUiState *state)
{
    wchar_t directory[MAX_PATH], root[MAX_PATH], identity[MAX_PATH];
    const UINT length = GetWindowsDirectoryW(directory, MAX_PATH);
    if (length == 0U || length >= MAX_PATH ||
        !GetVolumePathNameW(directory, root, MAX_PATH) ||
        !GetVolumeNameForVolumeMountPointW(root, identity, MAX_PATH))
        return false;
    ULARGE_INTEGER available, total, free_bytes;
    if (!GetDiskFreeSpaceExW(root, &available, &total, &free_bytes)) return false;
    wchar_t expected[64];
    (void)swprintf(expected, sizeof(expected) / sizeof(expected[0]), L"%llu",
                   (unsigned long long)total.QuadPart);
    show_page(state, LSM_TAB_FILESYSTEMS);
    const ULONGLONG deadline = GetTickCount64() + 18000ULL;
    while (GetTickCount64() < deadline) {
        refresh_active_page(state);
        const int count = ListView_GetItemCount(state->filesystem_list);
        for (int row = 0; row < count; ++row) {
            wchar_t value[LSM_PATH_LEN] = L"";
            LVITEMW item = {0};
            item.pszText = value;
            item.cchTextMax = (int)(sizeof(value) / sizeof(value[0]));
            (void)SendMessageW(state->filesystem_list, LVM_GETITEMTEXTW,
                               (WPARAM)row, (LPARAM)&item);
            if (lstrcmpiW(value, identity) != 0) continue;
            item.iSubItem = 3;
            value[0] = L'\0';
            (void)SendMessageW(state->filesystem_list, LVM_GETITEMTEXTW,
                               (WPARAM)row, (LPARAM)&item);
            if (lstrcmpW(value, expected) != 0) return false;
            if (!IsWindowVisible(state->filesystem_list) ||
                IsWindowVisible(state->process_list)) return false;
            show_page(state, LSM_TAB_PERFORMANCE);
            if (IsWindowVisible(state->filesystem_list)) return false;
            return true;
        }
        Sleep(100U);
    }
    return false;
}

/* Observe the actual Details tab and its own process identity, including
 * the native Unicode image path rather than a synthetic process row. */
static bool qualify_details_page(LsmWindowsUiState *state)
{
    wchar_t expected_path[LSM_PATH_LEN];
    DWORD capacity = (DWORD)(sizeof(expected_path) / sizeof(expected_path[0]));
    if (!QueryFullProcessImageNameW(GetCurrentProcess(), 0U, expected_path, &capacity))
        return false;
    FILETIME creation, exit_time, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user))
        return false;
    const uint64_t instance = ((uint64_t)creation.dwHighDateTime << 32U) |
                              creation.dwLowDateTime;
    wchar_t pid_text[64];
    (void)swprintf(pid_text, sizeof(pid_text) / sizeof(pid_text[0]), L"%lu",
                   (unsigned long)GetCurrentProcessId());
    show_page(state, LSM_TAB_DETAILS);
    const ULONGLONG deadline = GetTickCount64() + 18000ULL;
    while (GetTickCount64() < deadline) {
        refresh_active_page(state);
        if (!state->process_list_current) {
            Sleep(100U);
            continue;
        }
        const int count = ListView_GetItemCount(state->details_list);
        for (int row = 0; row < count; ++row) {
            wchar_t value[LSM_PATH_LEN] = L"";
            LVITEMW item = {0};
            item.iSubItem = 1;
            item.pszText = value;
            item.cchTextMax = (int)(sizeof(value) / sizeof(value[0]));
            (void)SendMessageW(state->details_list, LVM_GETITEMTEXTW,
                               (WPARAM)row, (LPARAM)&item);
            if (lstrcmpW(value, pid_text) != 0) continue;
            item.iSubItem = 9;
            (void)SendMessageW(state->details_list, LVM_GETITEMTEXTW,
                               (WPARAM)row, (LPARAM)&item);
            if (lstrcmpW(value, L"N/A") == 0) continue;
            if (lstrcmpiW(value, expected_path) != 0) return false;
            item.iSubItem = 5;
            (void)SendMessageW(state->details_list, LVM_GETITEMTEXTW,
                               (WPARAM)row, (LPARAM)&item);
            wchar_t *end = NULL;
            const unsigned long handles = wcstoul(value, &end, 10);
            if (handles == 0U || !end || *end) return false;
            LVITEMW identity = {0};
            identity.mask = LVIF_PARAM;
            identity.iItem = row;
            if (!SendMessageW(state->details_list, LVM_GETITEMW, 0, (LPARAM)&identity) ||
                identity.lParam < 0 || (size_t)identity.lParam >= state->process_count ||
                state->processes[identity.lParam].instance_id != instance ||
                !IsWindowVisible(state->details_list) ||
                IsWindowVisible(state->process_list)) return false;
            show_page(state, LSM_TAB_PROCESSES);
            return IsWindowVisible(state->process_list) != FALSE &&
                   IsWindowVisible(state->details_list) == FALSE;
        }
        Sleep(100U);
    }
    return false;
}

static bool qualify_app_history_page(LsmWindowsUiState *state)
{
    wchar_t expected[LSM_PATH_LEN];
    DWORD size = LSM_PATH_LEN;
    if (!QueryFullProcessImageNameW(GetCurrentProcess(), 0, expected, &size)) return false;
    show_page(state, LSM_TAB_PERFORMANCE);
    const ULONGLONG deadline = GetTickCount64() + 18000ULL;
    bool found = false;
    while (!found && GetTickCount64() < deadline) {
        refresh_active_page(state);
        size_t count = 0;
        const LsmWindowsHistoryRow *rows = lsm_windows_history_rows(state->app_history, &count);
        for (size_t i = 0; i < count; ++i) {
            wchar_t actual[LSM_PATH_LEN];
            text_to_wide(rows[i].executable, actual, LSM_PATH_LEN);
            if (lstrcmpiW(actual, expected) == 0) found = true;
        }
        if (!found) Sleep(100U);
    }
    if (!found) return false;
    show_page(state, LSM_TAB_APP_HISTORY);
    if (!IsWindowVisible(state->app_history_list) ||
        IsWindowVisible(state->process_list)) return false;
    const int count = ListView_GetItemCount(state->app_history_list);
    found = false;
    for (int i = 0; i < count; ++i) {
        wchar_t actual[LSM_PATH_LEN] = L"";
        LVITEMW item = {0};
        item.iSubItem = 7;
        item.pszText = actual;
        item.cchTextMax = LSM_PATH_LEN;
        (void)SendMessageW(state->app_history_list, LVM_GETITEMTEXTW,
                          (WPARAM)i, (LPARAM)&item);
        if (lstrcmpiW(actual, expected) == 0) found = true;
    }
    show_page(state, LSM_TAB_PERFORMANCE);
    return found && !IsWindowVisible(state->app_history_list);
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous_instance,
                   LPSTR command_line, int show_command)
{
    (void)previous_instance;
    const bool filesystem_qualification = command_line &&
        lstrcmpA(command_line, "--filesystems-qualification") == 0;
    const bool details_qualification = command_line &&
        lstrcmpA(command_line, "--details-qualification") == 0;
    const bool services_qualification = command_line &&
        lstrcmpA(command_line, "--services-qualification") == 0;
    const bool users_qualification = command_line &&
        lstrcmpA(command_line, "--users-qualification") == 0;
    const bool startup_qualification = command_line &&
        lstrcmpA(command_line, "--startup-apps-qualification") == 0;
    const bool history_qualification = command_line &&
        lstrcmpA(command_line, "--app-history-qualification") == 0;
    const bool startup_smoke = filesystem_qualification || details_qualification || services_qualification || users_qualification || startup_qualification || history_qualification ||
        (command_line && lstrcmpA(command_line, "--startup-smoke") == 0);
    if (startup_smoke)
        write_startup_smoke_status("entry\n");

    INITCOMMONCONTROLSEX common_controls;
    ZeroMemory(&common_controls, sizeof(common_controls));
    common_controls.dwSize = sizeof(common_controls);
    common_controls.dwICC = ICC_LISTVIEW_CLASSES;
    if (!InitCommonControlsEx(&common_controls)) {
        if (startup_smoke)
            write_startup_smoke_status("common_controls_failed\n");
        return EXIT_FAILURE;
    }

    (void)SetProcessDPIAware();

    static const wchar_t class_name[] =
        L"SystemMonitorWindows";

    WNDCLASSEXW window_class;
    ZeroMemory(&window_class, sizeof(window_class));
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = lsm_windows_window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, IDC_ARROW);
    window_class.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    window_class.hIconSm = LoadIconW(NULL, IDI_APPLICATION);
    window_class.hbrBackground =
        (HBRUSH)GetStockObject(BLACK_BRUSH);
    window_class.lpszClassName = class_name;

    if (!RegisterClassExW(&window_class)) {
        if (startup_smoke) {
            write_startup_smoke_status("register_class_failed\n");
        } else {
            MessageBoxW(
                NULL, L"Unable to register the System Monitor window.",
                L"System Monitor", MB_OK | MB_ICONERROR);
        }
        return EXIT_FAILURE;
    }

    LsmWindowsUiState *state = calloc(1U, sizeof(*state));
    if (!state) {
        if (startup_smoke) {
            write_startup_smoke_status("state_allocation_failed\n");
        } else {
            MessageBoxW(
                NULL, L"Unable to allocate System Monitor application state.",
                L"System Monitor", MB_OK | MB_ICONERROR);
        }
        return EXIT_FAILURE;
    }
    state->instance = instance;
    state->startup_smoke = startup_smoke;
    state->theme.design = infiltratr_design_metrics();
    if (!lsm_windows_theme_design_supported(state->theme.design)) {
        if (startup_smoke) {
            write_startup_smoke_status("design_contract_failed\n");
        } else {
            MessageBoxW(
                NULL, L"Libraries design contract is unavailable.",
                L"System Monitor", MB_OK | MB_ICONERROR);
        }
        free(state);
        return EXIT_FAILURE;
    }
    state->theme.mode = INFILTRATR_THEME_NIGHT;
    if (!lsm_windows_theme_resolve(&state->theme)) {
        if (startup_smoke) {
            write_startup_smoke_status("theme_contract_failed\n");
        } else {
            MessageBoxW(
                NULL, L"Libraries theme contract is unavailable.",
                L"System Monitor", MB_OK | MB_ICONERROR);
        }
        free(state);
        return EXIT_FAILURE;
    }
    state->hovered_tab = -1;
    state->hovered_performance_item = -1;
    state->hovered_overview_item = -1;
    state->hovered_menu = -1;

    int initial_width = 1180;
    int initial_height = 760;
    RECT workarea;
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0U, &workarea, 0U)) {
        const int available_width = (int)(workarea.right - workarea.left);
        const int available_height = (int)(workarea.bottom - workarea.top);
        const int maximum_width =
            available_width > 64 ? available_width - 32 : available_width;
        const int maximum_height =
            available_height > 96 ? available_height - 64 : available_height;
        if (initial_width > maximum_width) initial_width = maximum_width;
        if (initial_height > maximum_height) initial_height = maximum_height;
    }

    HWND window = CreateWindowExW(
        0U, class_name, L"System Monitor",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, initial_width, initial_height,
        NULL, NULL, instance, state);
    if (!window) {
        if (startup_smoke) {
            write_startup_smoke_status("create_window_failed\n");
        } else {
            MessageBoxW(
                NULL, L"Unable to create the System Monitor window.",
                L"System Monitor", MB_OK | MB_ICONERROR);
        }
        destroy_state(state);
        free(state);
        return EXIT_FAILURE;
    }

    ShowWindow(
        window,
        show_command == SW_HIDE ? SW_SHOWNORMAL : show_command);
    UpdateWindow(window);

    if (history_qualification) {
        const bool okay = qualify_app_history_page(state);
        write_startup_smoke_status(okay ? "app_history_success\n" : "app_history_failed\n");
        DestroyWindow(window);
        if (!lsm_windows_process_runtime_abandoned(&state->process_runtime)) free(state);
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (startup_qualification) {
        const bool okay = qualify_startup_page(state);
        write_startup_smoke_status(okay ? "startup_apps_success\n" : "startup_apps_failed\n");
        DestroyWindow(window);
        if (!lsm_windows_process_runtime_abandoned(&state->process_runtime)) free(state);
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (users_qualification) {
        const bool okay = qualify_users_page(state);
        write_startup_smoke_status(okay ? "users_success\n" : "users_failed\n");
        DestroyWindow(window);
        if (!lsm_windows_process_runtime_abandoned(&state->process_runtime)) free(state);
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (services_qualification) {
        const bool okay = qualify_services_page(state);
        write_startup_smoke_status(okay ? "services_success\n" : "services_failed\n");
        DestroyWindow(window);
        if (!lsm_windows_process_runtime_abandoned(&state->process_runtime)) free(state);
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (details_qualification) {
        const bool okay = qualify_details_page(state);
        write_startup_smoke_status(okay ? "details_success\n" : "details_failed\n");
        DestroyWindow(window);
        if (!lsm_windows_process_runtime_abandoned(&state->process_runtime))
            free(state);
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (filesystem_qualification) {
        const bool okay = qualify_filesystem_page(state);
        write_startup_smoke_status(okay ? "filesystems_success\n" :
                                           "filesystems_failed\n");
        DestroyWindow(window);
        if (!lsm_windows_process_runtime_abandoned(&state->process_runtime)) free(state);
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (startup_smoke) {
        const bool visible = IsWindowVisible(window) != FALSE;
        RECT client;
        const bool sized =
            GetClientRect(window, &client) != FALSE &&
            client.right > client.left &&
            client.bottom > client.top;
        if (!visible)
            write_startup_smoke_status("window_not_visible\n");
        else if (!sized)
            write_startup_smoke_status("client_rect_invalid\n");
        else
            write_startup_smoke_status("success\n");
        DestroyWindow(window);
        free(state);
        return visible && sized ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    PostMessageW(
        window, LSM_WINDOWS_MESSAGE_START_BACKEND, 0U, 0);

    MSG message;
    BOOL result;
    while ((result = GetMessageW(&message, NULL, 0U, 0U)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    /* A failed GetMessageW does not supply a valid quit code. Tear down the
     * window synchronously so its WM_DESTROY path stops owned workers. */
    if (result == -1 && IsWindow(window))
        DestroyWindow(window);
    const int status = result == -1 ? EXIT_FAILURE : (int)message.wParam;
    /*
     * A process worker that ignored cancellation still owns process-related
     * members of this state until process termination. Intentionally leave
     * that one state allocation to the OS in this exceptional shutdown path;
     * freeing it here would create a use-after-free race.
     */
    if (!lsm_windows_process_runtime_abandoned(&state->process_runtime))
        free(state);
    return status;
}
