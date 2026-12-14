// QuickPanel: 按住鼠标后退键拖动，弹出三列快捷启动面板
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <dwmapi.h>
#include <objbase.h>
#include <cstdlib>
#include <string>
#include <vector>
#ifdef _MSC_VER
#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "ole32")
#pragma comment(lib, "shcore")
#pragma comment(lib, "dwmapi")
#endif

struct Item { std::wstring name, target, args; };

enum { MSG_DOWN = WM_APP, MSG_MOVE, MSG_UP, MSG_CANCEL, MSG_TRAY, MSG_HOOKFAIL };
enum { TIMER_BUSY = 1 };
enum { COLS = 3 };                                   // 左、中、右三列
enum { HIT_NONE = -1 };                              // 其余 >= 0 的是项目：行 * COLS + 列
enum { SEC_LEFT, SEC_MIDDLE, SEC_RIGHT, SEC_SIZE };  // config.ini 里的段，前三个正好对应三列
const ULONG_PTR SIG = 0x51504E4C;  // 标记本程序注入的事件
const wchar_t* APP = L"QuickPanel";

static std::vector<Item> g_items[COLS];
static std::wstring g_dir;
static HWND g_wnd;
static HFONT g_font;
static POINT g_start;
static RECT g_rc;  // 面板的屏幕区域
static int g_w[COLS], g_row, g_dpi = 96, g_hover = HIT_NONE;
// config.ini 的 [size] 选项，单位是 100% 缩放下的像素
enum { ROW_HEIGHT, MIN_WIDTH, MAX_WIDTH, PADDING, FONT_SIZE, DRAG_DISTANCE, OPT_COUNT };
static const wchar_t* OPT_KEYS[OPT_COUNT] = { L"row_height", L"min_width", L"max_width",
                                              L"padding", L"font_size", L"drag_distance" };
static const int OPT_DEFAULTS[OPT_COUNT] = { 34, 110, 320, 32, 14, 10 };
static int g_opt[OPT_COUNT];
static bool g_shown;
static UINT g_taskbarMsg;
static DWORD g_hookTid;
static RECT g_mon;       // 最近用到的显示器范围，ToPoint 的快速路径
static int g_layoutDpi;  // 字体和列宽是按哪个 DPI 算的，0 表示需要重算
// 钩子线程 → UI 线程共享的状态
static volatile LONG64 g_pos;        // 最新鼠标位置：低 32 位 x，高 32 位 y
static volatile LONG g_movePending;  // 已有一条 MSG_MOVE 在排队，钩子就不再重复投递
static volatile LONG g_passThrough;  // 1：全屏游戏/放映中，后退键直接放行
// 双缓冲位图：只增不减，重复使用
static HDC g_mem;
static HBITMAP g_bmp;
static int g_bw, g_bh;

static int S(int v) { return MulDiv(v, g_dpi, 96); }
static int Limit(int v, int lo, int hi) { if (v > hi) v = hi; return v < lo ? lo : v; }

static std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r"), b = s.find_last_not_of(L" \t\r");
    return a == std::wstring::npos ? L"" : s.substr(a, b - a + 1);
}

static void LoadConfig() {
    for (auto& v : g_items) v.clear();
    g_layoutDpi = 0;  // 配置变了，字体/列宽缓存作废
    for (int i = 0; i < OPT_COUNT; i++) g_opt[i] = OPT_DEFAULTS[i];
    std::string raw;
    HANDLE f = CreateFileW((g_dir + L"config.ini").c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        char buf[4096];
        DWORD n;
        while (ReadFile(f, buf, sizeof buf, &n, nullptr) && n) raw.append(buf, n);
        CloseHandle(f);
    }
    if (raw.compare(0, 3, "\xEF\xBB\xBF") == 0) raw.erase(0, 3);

    // 优先按 UTF-8 解码，失败则按系统 ANSI（如 GBK）
    UINT cp = CP_UTF8;
    int len = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(), nullptr, 0);
    if (!len) {
        cp = CP_ACP;
        len = MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), nullptr, 0);
    }
    std::wstring text(len, 0);
    if (len) MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), &text[0], len);

    int col = -1;
    for (size_t pos = 0; pos < text.size();) {
        size_t end = text.find(L'\n', pos);
        if (end == std::wstring::npos) end = text.size();
        std::wstring line = Trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == L'#' || line[0] == L';') continue;
        if (line == L"[left]") col = SEC_LEFT;
        else if (line == L"[middle]") col = SEC_MIDDLE;
        else if (line == L"[right]") col = SEC_RIGHT;
        else if (line == L"[size]") col = SEC_SIZE;
        else if (line[0] == L'[' && line.back() == L']' && line.find(L'|') == std::wstring::npos)
            col = -1;  // 不认识的段（比如旧版的 [top]、[bottom]）：里面的内容一律忽略
        else if (col == SEC_SIZE) {
            size_t e = line.find(L'=');
            if (e == std::wstring::npos) continue;
            std::wstring key = Trim(line.substr(0, e));
            const wchar_t* num = line.c_str() + e + 1;
            wchar_t* stop;
            int v = (int)wcstol(num, &stop, 10);  // 数字后面可以跟行尾注释
            for (int i = 0; i < OPT_COUNT; i++)
                if (stop != num && key == OPT_KEYS[i]) g_opt[i] = Limit(v, 1, 1000);
        }
        else if (col >= 0) {
            size_t a = line.find(L'|');
            if (a == std::wstring::npos) continue;
            size_t b = line.find(L'|', a + 1);
            Item it;
            it.name = Trim(line.substr(0, a));
            it.target = Trim(line.substr(a + 1, b == std::wstring::npos ? b : b - a - 1));
            if (b != std::wstring::npos) it.args = Trim(line.substr(b + 1));
            if (!it.name.empty() && !it.target.empty()) g_items[col].push_back(it);
        }
    }
    if (g_items[0].empty() && g_items[1].empty() && g_items[2].empty())
        MessageBoxW(nullptr, L"没有读到任何项目，请检查 exe 同目录下的 config.ini。", APP, MB_ICONWARNING);
}

// 在独立线程启动，避免卡住鼠标钩子
static DWORD WINAPI LaunchThread(void* p) {
    Item* it = (Item*)p;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INPUT in{};  // 空输入事件：让本进程获得把新窗口带到前台的资格
    in.type = INPUT_MOUSE;
    in.mi.dwExtraInfo = SIG;
    SendInput(1, &in, sizeof in);
    AllowSetForegroundWindow(ASFW_ANY);

    size_t slash = it->target.find_last_of(L'\\');
    std::wstring dir = slash == std::wstring::npos ? L"" : it->target.substr(0, slash + 1);
    SHELLEXECUTEINFOW se{};
    se.cbSize = sizeof se;
    se.fMask = SEE_MASK_NOASYNC | SEE_MASK_DOENVSUBST;
    se.lpFile = it->target.c_str();
    se.lpParameters = it->args.empty() ? nullptr : it->args.c_str();
    se.lpDirectory = dir.empty() ? nullptr : dir.c_str();
    se.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&se);  // 失败时系统自带错误提示
    delete it;
    CoUninitialize();
    return 0;
}

static void ReplayBack() {
    INPUT in[2]{};
    for (int i = 0; i < 2; i++) {
        in[i].type = INPUT_MOUSE;
        in[i].mi.dwFlags = i ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
        in[i].mi.mouseData = XBUTTON1;
        in[i].mi.dwExtraInfo = SIG;
    }
    SendInput(2, in, sizeof(INPUT));
}

static RECT MonitorRect(POINT p, bool work) {
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    return work ? mi.rcWork : mi.rcMonitor;
}

// 钩子坐标在屏幕边缘可能越界，这里收回到屏幕内
static POINT ToPoint(LONG x, LONG y) {
    POINT p{ x, y };
    if (!PtInRect(&g_mon, p)) {  // 绝大多数移动都落在缓存的显示器内，省掉两次系统调用
        g_mon = MonitorRect(p, false);
        p.x = Limit(p.x, g_mon.left, g_mon.right - 1);
        p.y = Limit(p.y, g_mon.top, g_mon.bottom - 1);
    }
    return p;
}

static void EnsureLayout() {
    if (g_layoutDpi == g_dpi) return;
    if (g_font) DeleteObject(g_font);
    g_font = CreateFontW(-S(g_opt[FONT_SIZE]), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                         CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    HDC dc = GetDC(g_wnd);
    HGDIOBJ old = SelectObject(dc, g_font);
    for (int c = 0; c < COLS; c++) {
        g_w[c] = S(g_opt[MIN_WIDTH]);
        for (const Item& it : g_items[c]) {
            SIZE sz;
            GetTextExtentPoint32W(dc, it.name.c_str(), (int)it.name.size(), &sz);
            g_w[c] = Limit(sz.cx + S(g_opt[PADDING]), g_w[c], S(g_opt[MAX_WIDTH]));
        }
    }
    SelectObject(dc, old);
    ReleaseDC(g_wnd, dc);
    g_row = S(g_opt[ROW_HEIGHT]);
    g_layoutDpi = g_dpi;
}

// 面板行数：取最长的那一列，至少一行
static int PanelRows() {
    int rows = 1;
    for (const auto& v : g_items)
        if ((int)v.size() > rows) rows = (int)v.size();
    return rows;
}

static void ShowPanel() {
    EnsureLayout();
    int w = g_w[0] + g_w[1] + g_w[2], h = g_row * PanelRows();
    RECT area = MonitorRect(g_start, true);
    int x = Limit(g_start.x - g_w[0] - g_w[1] / 2, area.left, area.right - w);  // 按下点落在中间列的正中
    int y = Limit(g_start.y - h / 2, area.top, area.bottom - h);
    g_rc = { x, y, x + w, y + h };
    g_hover = HIT_NONE;
    g_shown = true;
    SetWindowPos(g_wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static void HidePanel() {
    if (!g_shown) return;
    g_shown = false;
    ShowWindow(g_wnd, SW_HIDE);
}

static int HitTest(POINT p) {
    if (!PtInRect(&g_rc, p)) return HIT_NONE;
    int x = p.x - g_rc.left, row = (p.y - g_rc.top) / g_row;
    int col = x >= g_w[0] + g_w[1] ? 2 : x >= g_w[0] ? 1 : 0;
    return row < (int)g_items[col].size() ? row * COLS + col : HIT_NONE;
}

static RECT CellRect(int hit) {  // 以面板左上角为原点，hit 不能是 HIT_NONE
    int c = hit % COLS, i = hit / COLS, x = 0;
    for (int k = 0; k < c; k++) x += g_w[k];
    return { x, i * g_row, x + g_w[c], (i + 1) * g_row };
}

static void EnsureBackBuffer(HDC ref, int w, int h) {
    if (g_mem && w <= g_bw && h <= g_bh) return;
    int nw = w > g_bw ? w : g_bw, nh = h > g_bh ? h : g_bh;
    HBITMAP nb = CreateCompatibleBitmap(ref, nw, nh);
    if (!nb) return;
    if (!g_mem) g_mem = CreateCompatibleDC(ref);
    HGDIOBJ prev = SelectObject(g_mem, nb);
    if (g_bmp) DeleteObject(prev);  // prev 就是旧位图；首次选入时 prev 是系统自带的，不用删
    g_bmp = nb;
    g_bw = nw;
    g_bh = nh;
}

static void Paint(HDC dc, int w, int h) {
    auto fill = [&](const RECT& r, COLORREF c) {
        SetDCBrushColor(dc, c);
        FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
    };
    auto cell = [&](RECT r, const wchar_t* s, bool hot) {
        if (!RectVisible(dc, &r)) return;  // 不在脏区内的格子直接跳过
        if (hot) fill(r, RGB(0, 103, 192));
        DrawTextW(dc, s, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    };
    RECT all{ 0, 0, w, h };
    fill(all, RGB(36, 36, 36));
    SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(240, 240, 240));
    for (int c = 0; c < COLS; c++)
        for (int i = 0; i < (int)g_items[c].size(); i++)
            cell(CellRect(i * COLS + c), g_items[c][i].name.c_str(), g_hover == i * COLS + c);
    SetDCBrushColor(dc, RGB(90, 90, 90));
    FrameRect(dc, &all, (HBRUSH)GetStockObject(DC_BRUSH));
}

// 全屏游戏/放映时后退键放行。结果缓存起来，钩子里只读变量，不再调用 shell API
static void RefreshBusy() {
    QUERY_USER_NOTIFICATION_STATE q = QUNS_ACCEPTS_NOTIFICATIONS;
    SHQueryUserNotificationState(&q);
    InterlockedExchange(&g_passThrough, q == QUNS_BUSY || q == QUNS_RUNNING_D3D_FULL_SCREEN ||
                                        q == QUNS_PRESENTATION_MODE);
}

static void Tray(DWORD action) {
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof n;
    n.hWnd = g_wnd;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    n.uCallbackMessage = MSG_TRAY;
    n.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpyW(n.szTip, APP);
    Shell_NotifyIconW(action, &n);
}

static void TrayMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"重新加载配置");
    AppendMenuW(m, MF_STRING, 2, L"退出");
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_wnd);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, g_wnd, nullptr);
    DestroyMenu(m);
    if (cmd == 1) LoadConfig();
    else if (cmd == 2) DestroyWindow(g_wnd);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case MSG_DOWN: {
        InterlockedExchange(&g_movePending, 0);
        HidePanel();
        g_mon = RECT{};  // 每次按下重新取一次显示器范围，显示器配置变了也不会用到旧值
        g_start = ToPoint((LONG)wp, (LONG)lp);
        UINT dx = 96, dy = 96;
        GetDpiForMonitor(MonitorFromPoint(g_start, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &dx, &dy);
        g_dpi = dx;
        return 0;
    }
    case MSG_MOVE: {
        InterlockedExchange(&g_movePending, 0);  // 先清标志再读坐标，才不会漏掉最后一次移动
        ULONGLONG v = (ULONGLONG)InterlockedCompareExchange64(&g_pos, 0, 0);
        POINT p = ToPoint((LONG)(ULONG)v, (LONG)(ULONG)(v >> 32));
        if (!g_shown) {
            int th = S(g_opt[DRAG_DISTANCE]);  // 横向或纵向任一方向超过阈值才弹出
            if (abs((int)(p.x - g_start.x)) <= th && abs((int)(p.y - g_start.y)) <= th) return 0;
            ShowPanel();
        }
        int hit = HitTest(p);
        if (hit != g_hover) {  // 只让旧、新两个格子失效，而不是整个面板
            RECT r;
            if (g_hover != HIT_NONE) { r = CellRect(g_hover); InvalidateRect(h, &r, FALSE); }
            if (hit != HIT_NONE)     { r = CellRect(hit);     InvalidateRect(h, &r, FALSE); }
            g_hover = hit;
        }
        return 0;
    }
    case MSG_UP: {
        bool shown = g_shown;
        int hit = shown ? HitTest(ToPoint((LONG)wp, (LONG)lp)) : HIT_NONE;
        HidePanel();  // 必须先隐藏，补发的后退键才能落到原窗口
        if (!shown) {
            ReplayBack();  // 没拖出面板：当作一次普通的后退点击
        } else if (hit != HIT_NONE) {
            Item* it = new Item(g_items[hit % COLS][hit / COLS]);
            HANDLE t = CreateThread(nullptr, 0, LaunchThread, it, 0, nullptr);
            if (t) CloseHandle(t); else delete it;
        }
        return 0;
    }
    case MSG_CANCEL:
        HidePanel();
        return 0;
    case MSG_HOOKFAIL:
        MessageBoxW(nullptr, L"无法安装鼠标钩子。", APP, MB_ICONERROR);
        DestroyWindow(h);
        return 0;
    case WM_TIMER:
        if (wp == TIMER_BUSY) RefreshBusy();
        return 0;
    case MSG_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) TrayMenu();
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        const RECT& r = ps.rcPaint;
        int w = g_rc.right - g_rc.left, ht = g_rc.bottom - g_rc.top;
        EnsureBackBuffer(dc, w, ht);
        IntersectClipRect(g_mem, r.left, r.top, r.right, r.bottom);  // 只重画脏区
        Paint(g_mem, w, ht);
        SelectClipRgn(g_mem, nullptr);
        BitBlt(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, g_mem, r.left, r.top, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(h, TIMER_BUSY);
        PostThreadMessageW(g_hookTid, WM_QUIT, 0, 0);  // 让钩子线程退出
        Tray(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_taskbarMsg) Tray(NIM_ADD);  // 资源管理器重启后恢复托盘图标
    return DefWindowProcW(h, msg, wp, lp);
}

// 钩子里只记状态、发消息，保证立即返回
static LRESULT CALLBACK MouseHook(int code, WPARAM wp, LPARAM lp) {
    static int state;     // 0 空闲，1 后退键按住中，2 已取消但后退键未松开
    static WPARAM eatUp;  // 需要一并拦截的左/右键松开消息
    const MSLLHOOKSTRUCT* m = (const MSLLHOOKSTRUCT*)lp;
    if (code == HC_ACTION && m->dwExtraInfo != SIG) {
        auto post = [&](UINT msg) { PostMessageW(g_wnd, msg, m->pt.x, m->pt.y); };
        bool back = HIWORD(m->mouseData) == XBUTTON1;
        if (wp == WM_XBUTTONDOWN && back) {
            // 全屏游戏、放映时放行（状态由 UI 线程定时刷新，这里只读缓存）
            if (!g_passThrough) {
                state = 1;
                post(MSG_DOWN);
                return 1;
            }
            state = 0;
        } else if (wp == WM_XBUTTONUP && back && state) {
            if (state == 1) post(MSG_UP);
            state = 0;
            return 1;
        } else if (wp == WM_MOUSEMOVE && state == 1) {
            // 只记录最新位置；UI 线程还没取走上一条时不再重复投递
            InterlockedExchange64(&g_pos, (LONG64)(((ULONGLONG)(ULONG)m->pt.y << 32) | (ULONG)m->pt.x));
            if (!InterlockedExchange(&g_movePending, 1) && !PostMessageW(g_wnd, MSG_MOVE, 0, 0))
                InterlockedExchange(&g_movePending, 0);  // 队列满了投递失败，别把标志卡死
        } else if ((wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN) && state == 1) {
            state = 2;
            eatUp = wp + 1;
            post(MSG_CANCEL);
            return 1;
        } else if (eatUp && wp == eatUp) {
            eatUp = 0;
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// 钩子独占一个线程：UI 线程画图、读盘卡顿时，不会拖慢全系统的鼠标输入
static DWORD WINAPI HookThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);  // 可选：线程几乎不占 CPU，只为降低高负载时的调度延迟
    HHOOK hk = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, GetModuleHandleW(nullptr), 0);
    if (!hk) {
        PostMessageW(g_wnd, MSG_HOOKFAIL, 0, 0);
        return 1;
    }
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {}  // 钩子回调靠这个循环驱动，线程里不做别的事
    UnhookWindowsHookEx(hk);
    return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    CreateMutexW(nullptr, FALSE, L"Local\\QuickPanel.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = exe;
    g_dir.erase(g_dir.find_last_of(L'\\') + 1);
    LoadConfig();

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = APP;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    g_taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, APP, APP, WS_POPUP,
                            0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    BOOL off = TRUE;  // 关掉系统给窗口显示/隐藏加的淡入淡出，面板即出即走
    DwmSetWindowAttribute(g_wnd, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof off);
    Tray(NIM_ADD);
    RefreshBusy();
    SetTimer(g_wnd, TIMER_BUSY, 1000, nullptr);
    HANDLE ht = CreateThread(nullptr, 0, HookThread, nullptr, 0, &g_hookTid);
    if (!ht) {
        MessageBoxW(nullptr, L"无法安装鼠标钩子。", APP, MB_ICONERROR);
        Tray(NIM_DELETE);
        return 1;
    }
    CloseHandle(ht);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
