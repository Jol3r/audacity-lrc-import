/*
 * lrc_import.c — 「LRC 歌词导入」Audacity 4 扩展的原生辅助 DLL（纯 C，只依赖 Windows 系统库）
 *
 * Audacity 4 的 JS 扩展 API 没有文件选择框，也没有任意文件读取接口
 * （只有受限制的 api.filesystem / MuseApi.Interactive.info|warning|error|question）。
 * 同一个 DLL 既是启动时注册拖放的原生模块，也通过 extension_dispatch_v0 供 JS 调用。
 *
 *   "pickFile"  (args: [默认目录(可选字符串)]) -> 返回选中的文件完整路径；取消返回空字符串
 *                使用系统标准“打开文件”对话框（IFileOpenDialog）。
 *   "readText"  (args: [文件完整路径]) -> 返回文件文本（UTF-8 字符串，已自动识别 BOM/UTF-16/ANSI）
 *   "ping"      () -> 返回版本字符串，用于自检
 *
 *   "installDropSupport" / "takeDroppedPaths" 注册 OLE 拖放目标并取走待导入的文件路径。
 *   "refreshUi" 在工程提交后通过撤销和重做快捷键刷新标签轨道。
 * 使用仓库根目录的 build.cmd 编译正式版，测试版的编译参数见 README.md。
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <windows.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <ole2.h>
#include <oleidl.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ---- 与 Audacity src/extensions/native/nativeextension.h 保持一致的 ABI ---- */
#define EXT_STATUS_OK ((int32_t)0)
#define EXT_STATUS_ERROR ((int32_t)1)
#define EXT_STATUS_UNKNOWN_CALL ((int32_t)2)
#define EXT_STATUS_INVALID_ARGUMENT ((int32_t)3)

#define EXT_VALUE_NONE ((uint32_t)0)
#define EXT_VALUE_BOOL ((uint32_t)1)
#define EXT_VALUE_NUMBER ((uint32_t)2)
#define EXT_VALUE_STRING ((uint32_t)3)
#define EXT_VALUE_OBJECT ((uint32_t)4)
#define EXT_VALUE_BUFFER ((uint32_t)5)

#pragma pack(push, 8)
typedef struct ext_buffer {
    void* data;
    uint64_t size;
} ext_buffer;

typedef struct ext_value {
    uint32_t type;
    union {
        bool as_bool;
        double as_number;
        const char* as_string;
        void* as_object;
        ext_buffer as_buffer;
    };
} ext_value;
#pragma pack(pop)

/* Audacity 在本次调用返回后、下一次调用前复制字符串。
 * 扩展脚本与原生调用都在 GUI 线程上执行，这里用一个静态缓冲区即可。 */
static char* g_result = NULL;
static size_t g_resultCap = 0;

static void setResultString(ext_value* result, const char* utf8, size_t len)
{
    if (len + 1 > g_resultCap) {
        size_t cap = len + 1 + 1024;
        char* p = (char*)realloc(g_result, cap);
        if (!p) {
            if (result) result->type = EXT_VALUE_NONE;
            return;
        }
        g_result = p;
        g_resultCap = cap;
    }
    if (len) memcpy(g_result, utf8, len);
    g_result[len] = '\0';
    if (result) {
        result->type = EXT_VALUE_STRING;
        result->as_string = g_result;
    }
}

static const char* argString(const ext_value* args, uint32_t count, uint32_t index)
{
    if (!args || index >= count) return NULL;
    if (args[index].type != EXT_VALUE_STRING) return NULL;
    return args[index].as_string;
}

/* UTF-8 → 宽字符（调用方 free） */
static wchar_t* utf8ToWide(const char* s)
{
    if (!s || !*s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* 宽字符 → UTF-8（调用方 free） */
static char* wideToUtf8(const wchar_t* w, size_t wlen, size_t* outLen)
{
    int n;
    char* s;
    if (!w || wlen == 0) { if (outLen) *outLen = 0; return NULL; }
    n = WideCharToMultiByte(CP_UTF8, 0, w, (int)wlen, NULL, 0, NULL, NULL);
    if (n <= 0) { if (outLen) *outLen = 0; return NULL; }
    s = (char*)malloc((size_t)n + 1);
    if (!s) { if (outLen) *outLen = 0; return NULL; }
    WideCharToMultiByte(CP_UTF8, 0, w, (int)wlen, s, n, NULL, NULL);
    s[n] = '\0';
    if (outLen) *outLen = (size_t)n;
    return s;
}

/* ---- 文件对话框 ---- */
static wchar_t* pickFile(const wchar_t* initialDir)
{
    wchar_t* chosen = NULL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool needUninit = SUCCEEDED(hr);

    {
        IFileOpenDialog* dlg = NULL;
        hr = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void**)&dlg);
        if (SUCCEEDED(hr) && dlg) {
            DWORD options = 0;
            if (SUCCEEDED(IFileOpenDialog_GetOptions(dlg, &options))) {
                IFileOpenDialog_SetOptions(dlg, options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
            }
            IFileOpenDialog_SetTitle(dlg, L"选择 LRC 歌词文件");

            {
                static const COMDLG_FILTERSPEC filters[] = {
                    { L"LRC 歌词文件 (*.lrc)", L"*.lrc" },
                    { L"字幕/文本歌词 (*.srt; *.vtt; *.txt)", L"*.srt;*.vtt;*.txt" },
                    { L"所有文件 (*.*)", L"*.*" },
                };
                IFileOpenDialog_SetFileTypes(dlg, 3, filters);
                IFileOpenDialog_SetFileTypeIndex(dlg, 1);
            }

            if (initialDir && initialDir[0]) {
                IShellItem* folder = NULL;
                if (SUCCEEDED(SHCreateItemFromParsingName(initialDir, NULL, &IID_IShellItem, (void**)&folder)) && folder) {
                    IFileOpenDialog_SetDefaultFolder(dlg, folder);
                    IShellItem_Release(folder);
                }
            }

            hr = IFileOpenDialog_Show(dlg, NULL);
            if (SUCCEEDED(hr)) {
                IShellItem* item = NULL;
                if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item)) && item) {
                    PWSTR path = NULL;
                    if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                        size_t n = wcslen(path);
                        chosen = (wchar_t*)malloc((n + 1) * sizeof(wchar_t));
                        if (chosen) memcpy(chosen, path, (n + 1) * sizeof(wchar_t));
                        CoTaskMemFree(path);
                    }
                    IShellItem_Release(item);
                }
            }
            IFileOpenDialog_Release(dlg);
        }
    }
    if (needUninit) CoUninitialize();
    return chosen;
}

/* ---- 读文件并转 UTF-8：返回 malloc 的缓冲区（outLen 为字节数，不含结尾 0） ---- */
static char* readTextFile(const wchar_t* path, size_t* outLen)
{
    HANDLE h;
    LARGE_INTEGER sz;
    DWORD got = 0;
    unsigned char* buf;
    char* out = NULL;

    *outLen = 0;
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 16 * 1024 * 1024) { CloseHandle(h); return NULL; }
    buf = (unsigned char*)malloc((size_t)sz.QuadPart);
    if (!buf) { CloseHandle(h); return NULL; }
    if (!ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL)) { free(buf); CloseHandle(h); return NULL; }
    CloseHandle(h);

    if (got >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) {           /* UTF-8 BOM */
        size_t n = got - 3;
        out = (char*)malloc(n + 1);
        if (out) { memcpy(out, buf + 3, n); out[n] = '\0'; *outLen = n; }
    } else if (got >= 2 && buf[0] == 0xFF && buf[1] == 0xFE) {                        /* UTF-16LE */
        size_t cnt = (got - 2) / 2;
        wchar_t* w = (wchar_t*)malloc((cnt + 1) * sizeof(wchar_t));
        if (w) {
            memcpy(w, buf + 2, cnt * 2);
            w[cnt] = L'\0';
            out = wideToUtf8(w, cnt, outLen);
            free(w);
        }
    } else if (got >= 2 && buf[0] == 0xFE && buf[1] == 0xFF) {                        /* UTF-16BE */
        size_t cnt = (got - 2) / 2;
        wchar_t* w = (wchar_t*)malloc((cnt + 1) * sizeof(wchar_t));
        if (w) {
            size_t i;
            for (i = 0; i < cnt; i++) w[i] = (wchar_t)((buf[2 + i * 2] << 8) | buf[3 + i * 2]);
            w[cnt] = L'\0';
            out = wideToUtf8(w, cnt, outLen);
            free(w);
        }
    } else {
        /* 无 BOM：先按 UTF-8 严格校验；不合法则按系统 ANSI 代码页（GBK 等）转 UTF-8 */
        int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)buf, (int)got, NULL, 0);
        if (wn > 0) {
            out = (char*)malloc(got + 1);
            if (out) { memcpy(out, buf, got); out[got] = '\0'; *outLen = got; }
        } else {
            int an = MultiByteToWideChar(CP_ACP, 0, (const char*)buf, (int)got, NULL, 0);
            if (an > 0) {
                wchar_t* w = (wchar_t*)malloc((size_t)an * sizeof(wchar_t));
                if (w) {
                    MultiByteToWideChar(CP_ACP, 0, (const char*)buf, (int)got, w, an);
                    out = wideToUtf8(w, (size_t)an, outLen);
                    free(w);
                }
            }
        }
    }
    free(buf);
    return out;
}

/* ---- 强制刷新界面（绕开 Audacity 4.0.2 的轨道列表通知缺口） ----
 *
 * 4.0.2 里 Audacity.Project 的 commit() 会把新标签轨道写进工程文档（保存后能正常看到），
 * 但没有调用 trackeditProject 的 trackAdded 通知，轨道面板的列表模型仍是旧的。
 * 走一次「撤销 → 重做」会让 UndoManager 的 changeDetection 发现轨道新增并 reload 界面。
 *
 * 做法：在调用线程（Audacity 的 GUI 线程）内临时用 SetKeyboardState 把 Ctrl / Ctrl+Shift
 * 标记为按下，SendMessage 向本进程主窗口发一个 Z 键，再恢复键盘状态。
 * 只在 commit() 刚完成、撤销栈顶就是本次导入时调用，因此撤销再重做不会碰到别的历史。
 */
static DWORD enumPid;
static HWND* enumOut;
static BOOL CALLBACK cbFindMainWindow(HWND h, LPARAM lp);

static int drop_is_candidate(HWND h, IDropTarget** outProp);
static int drop_hwnd_is_active(HWND hwnd);
static HWND drop_first_active_hwnd(void);

typedef struct DropMainFindCtx { HWND out; } DropMainFindCtx;
static BOOL CALLBACK cbFindMainCandidate(HWND h, LPARAM lp)
{
    DropMainFindCtx* c = (DropMainFindCtx*)lp;
    if (c->out) return FALSE;
    if (drop_is_candidate(h, NULL)) { c->out = h; return FALSE; }
    return TRUE;
}

static HWND findMainWindow(void)
{
    DWORD pid = GetCurrentProcessId();
    HWND found = NULL;
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    HWND active = drop_first_active_hwnd();
    if (active && IsWindow(active)) return active;   /* v1.0.2：已接管的主窗口最可靠（不会是欢迎页/对话框） */

    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fg && fgPid == pid) {
        /* 前台是本进程窗口：若它是带 OLE drop target 的真 Qt 主窗口（或当前已接管的窗口），用它；
         * 否则（欢迎页、info 对话框……）仍去找真正的主窗口。 */
        if (drop_hwnd_is_active(fg) || drop_is_candidate(fg, NULL)) return fg;
    }

    /* 其次：本进程、可见、无 owner、Qt 类、标题含 Audacity、已注册 OLE drop target 的窗口 */
    {
        DropMainFindCtx c;
        c.out = NULL;
        EnumWindows(cbFindMainCandidate, (LPARAM)&c);
        if (c.out) return c.out;
    }

    /* 兜底（老逻辑）：前台若是本进程窗口，或枚举到的第一个有标题的 Qt 窗口 */
    if (fg && fgPid == pid) found = fg;
    enumPid = pid;
    enumOut = &found;
    EnumWindows(cbFindMainWindow, 0);
    return found;
}

static BOOL CALLBACK cbFindMainWindow(HWND h, LPARAM lp)
{
    (void)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != enumPid) return TRUE;
    if (!IsWindowVisible(h)) return TRUE;
    if (*enumOut) return TRUE;
    wchar_t title[64] = {0};
    GetWindowTextW(h, title, 63);
    wchar_t cls[64] = {0};
    GetClassNameW(h, cls, 63);
    if (title[0] && wcsstr(cls, L"Qt") != NULL) {
        *enumOut = h;
        return FALSE;
    }
    return TRUE;
}

/* 通过系统输入注入（keybd_event）发送一个按键组合。
 * 试过 PostMessage + SetKeyboardState：消息能列出但 Qt 的快捷键匹配时灵时不灵，
 * 而且要求线程键盘状态一直保持——不可靠。keybd_event 更新的是系统级键盘状态，
 * Qt 的 QKeyEvent::modifiers() 能正确看到 Ctrl / Shift（实测 undo→redo 链路成功）。 */
static void sendChord(BYTE vk, int withShift)
{
    keybd_event(VK_CONTROL, 0, 0, 0);
    if (withShift) keybd_event(VK_SHIFT, 0, 0, 0);
    Sleep(20);
    keybd_event(vk, 0, 0, 0);
    keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
    if (withShift) keybd_event(VK_SHIFT, 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
}

static int foregroundIsOurs(void)
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static HWND g_refreshHwnd = NULL;
static int g_refreshPhase = 0;
static wchar_t* g_pendingMessage = NULL;

/* 定时器回调：完全在 Qt 自己的事件循环里跑，按顺序完成 撤销 → 重做 → 提示。 */
static void CALLBACK refreshTimerProc(HWND hwnd, UINT timerMsg, UINT_PTR id, DWORD now)
{
    (void)timerMsg;
    (void)now;
    if (g_refreshPhase == 1) {
        g_refreshPhase = 2;
        sendChord('Z', 1);                        /* Ctrl+Shift+Z → 重做，触发 UI reload */
        SetTimer(hwnd, id, 450, refreshTimerProc);
    } else if (g_refreshPhase == 2) {
        wchar_t* text = g_pendingMessage;
        KillTimer(hwnd, id);
        g_pendingMessage = NULL;
        g_refreshHwnd = NULL;
        g_refreshPhase = 0;
        if (text) {
            MessageBoxW(hwnd, text, L"LRC 歌词导入", MB_OK | MB_ICONINFORMATION);
            free(text);
        }
    }
}

/* 异步启动：立即返回 "scheduled"。
 * 之后必须在 Qt 事件循环里跑（本函数返回后就会跑），不能在此之前弹任何模态对话框——
 * 对话框打开时 doGlobalUndo() 里的 isProjectOpened() 不成立，撤销会被静默吞掉（实测）。
 * 所以结果提示由最后的定时器阶段用 MessageBoxW 显示（文字由 JS 传入）。
 * 前置条件：Audacity 窗口是前台窗口（用户刚通过菜单/快捷键/文件对话框操作，正常如此）。
 * 如果不是前台，返回 0，JS 回退到普通提示并建议用户手动 Ctrl+Z → Ctrl+Shift+Z。 */
static int refreshUi(const char* messageUtf8, const char** reason)
{
    HWND hwnd;
    wchar_t* text = NULL;
    if (g_refreshHwnd) { *reason = "fail:busy"; return 0; }
    if (!foregroundIsOurs()) {
        hwnd = findMainWindow();
        if (!hwnd) { *reason = "fail:no-window"; return 0; }
        SetForegroundWindow(hwnd);
        Sleep(30);
        if (!foregroundIsOurs()) { *reason = "fail:not-foreground"; return 0; }
    }
    hwnd = findMainWindow();
    if (!hwnd) { *reason = "fail:no-window"; return 0; }
    if (messageUtf8) {
        text = utf8ToWide(messageUtf8);
        if (!text) { *reason = "fail:message"; return 0; }
    }

    g_refreshHwnd = hwnd;
    g_refreshPhase = 1;
    g_pendingMessage = text;
    sendChord('Z', 0);                            /* Ctrl+Z → 撤销刚提交的本次导入 */
    SetTimer(hwnd, 0x4C52, 300, refreshTimerProc);
    *reason = "scheduled";
    return 1;
}

/* =================================================================================
 *  OLE 拖放拦截：把 .lrc 文件拖进 Audacity 工程即导入
 * =================================================================================
 *
 * Audacity 4.0.2 用 Qt 的 QWindowsOleDropTarget 作为主窗口的 OLE 拖放目标（IDropTarget），
 * 它注册在 HWND 上（OleDropTargetInterface 窗口属性就是它的指针，同进程可直接拿到）。
 * DropController::probeAudioFiles 只放行「音频扩展名 + 标签扩展名（txt/srt/vtt）」，.lrc 被无视。
 *
 * 做法：
 *   把 Qt 的 drop target 换下来（RevokeDragDrop），注册我们的 IDropTarget 包装对象；
 *   原来的 Qt 对象留着一份引用（AddRef）做转发。
 *   - DragEnter / DragOver / DragLeave / Drop 里，拖的文件里没有 .lrc → 原样转发给 Qt 的
 *     IDropTarget → Audacity 原本的音频拖放完全不受影响。
 *   - 拖的文件里有 .lrc → 接住这次拖放（只收 .lrc；同批其它文件忽略），Drop 时把路径放进
 *     待处理队列，然后用 keybd_event 发送扩展绑定的快捷键 Ctrl+Alt+Shift+L → 触发本扩展的
 *     action → JS 的 takeDroppedPaths() 取出路径直接导入（不再弹文件对话框）。
 *
 * 安装时机（v1.0.2）：
 *   同一份 lrc_import.dll 也是 Audacity 4.0.2 的原生模块（导出 GetVersionString / ModuleDispatch）。
 *   Audacity 启动时在 Au3WrapModule::onAllInited → ModuleManager::Initialize 里调用
 *   ModuleDispatch(ModuleInitialize)（此时窗口还没创建）。我们在那里创建一个隐藏的
 *   message-only 窗口并用 SetTimer 每 250ms 在 GUI 线程轮询（EnumThreadWindows 只遍历 GUI 线程自己的顶层窗口）：
 *     - 找真正的 Qt 主窗口（可见、无 owner、class 以 Qt 开头、标题含 "Audacity"、
 *       并且 OleDropTargetInterface 属性非空 —— 欢迎页/对话框不会被选中）；
 *     - OLE 还没就绪就等下一轮（欢迎页关闭、主窗口可用后再装）；
 *     - 窗口换了/重建 → 老的清理（先恢复 Qt 原对象、再 Release 我们持有的引用）、新的重新登记；
 *       槽位只有在 inactive 且 ref==0 时才复用（还有外部引用就不动它）；
 *     - 已经登记并且窗口属性仍指向我们的包装对象 → 不动（幂等）。
 *     - 窗口属性已不是我们（Qt 自己重注册了新 target）→ 只释放旧状态，不 Revoke、不覆盖 Qt 新 target。
 *   若模块没被启用，旧的入口仍然可用：调用扩展动作时 installDropSupport 会启动同一套轮询。
 */

/* ---------- 每个主窗口一个包装对象（COM 对象布局：vtable 指针在最前） ---------- */
typedef struct DropWrap {
    IDropTargetVtbl* lpVtbl;
    LONG ref;              /* COM 引用计数（对象在静态数组里，释放到 0 也保留槽位） */
    HWND hwnd;
    IDropTarget* orig;     /* 本对象持有一份引用（AddRef）的 Qt 原 drop target */
    int ours;              /* 当前这次拖放是否由我们接住（含 .lrc） */
    char* files;           /* 本次 .lrc 路径（UTF-8，'\n' 分隔） */
    int active;            /* 是否登记在案 */
    int timerArmed;        /* Drop 后设置的 20ms「触发快捷键」定时器还没触发/还没清 */
} DropWrap;

#define DROP_MAX_WRAPS 16
static DropWrap g_dt_wraps[DROP_MAX_WRAPS];
static IDropTargetVtbl g_dt_vtbl;
static DropWrap* drop_find_active(HWND hwnd);

/* 等 JS 来取的拖放路径 */
static char* g_dt_pending = NULL;
static ULONGLONG g_dt_pendingAt = 0;

static HRESULT STDMETHODCALLTYPE dt_QueryInterface(IDropTarget* This, REFIID riid, void** ppv);
static ULONG STDMETHODCALLTYPE dt_AddRef(IDropTarget* This);
static ULONG STDMETHODCALLTYPE dt_Release(IDropTarget* This);
static HRESULT STDMETHODCALLTYPE dt_DragEnter(IDropTarget* This, IDataObject* pDataObj,
                                              DWORD grfKeyState, POINTL pt, DWORD* pdwEffect);
static HRESULT STDMETHODCALLTYPE dt_DragOver(IDropTarget* This, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect);
static HRESULT STDMETHODCALLTYPE dt_DragLeave(IDropTarget* This);
static HRESULT STDMETHODCALLTYPE dt_Drop(IDropTarget* This, IDataObject* pDataObj,
                                         DWORD grfKeyState, POINTL pt, DWORD* pdwEffect);

/* 把 IDropTarget 的 vtable 装好（用函数指针，避免 MinGW 的 C 兼容层差异） */
static void init_drop_vtbl(void)
{
    if (g_dt_vtbl.QueryInterface) return;
    g_dt_vtbl.QueryInterface = dt_QueryInterface;
    g_dt_vtbl.AddRef = dt_AddRef;
    g_dt_vtbl.Release = dt_Release;
    g_dt_vtbl.DragEnter = dt_DragEnter;
    g_dt_vtbl.DragOver = dt_DragOver;
    g_dt_vtbl.DragLeave = dt_DragLeave;
    g_dt_vtbl.Drop = dt_Drop;
}

/* 取 IDataObject 里的 CF_HDROP 文件列表 → UTF-8 "\n" 分隔的下行；没有文件返回 NULL */
static char* drop_paths_from_dataobj(IDataObject* obj)
{
    FORMATETC fmt;
    STGMEDIUM stg;
    UINT n, i;
    char* out = NULL;
    size_t used = 0, cap = 0;
    HDROP hDrop;

    if (!obj) return NULL;
    memset(&fmt, 0, sizeof(fmt));
    fmt.cfFormat = CF_HDROP;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;
    memset(&stg, 0, sizeof(stg));
    if (FAILED(obj->lpVtbl->GetData(obj, &fmt, &stg))) return NULL;
    if (stg.tymed != TYMED_HGLOBAL || !stg.hGlobal) { ReleaseStgMedium(&stg); return NULL; }

    hDrop = (HDROP)stg.hGlobal;
    n = DragQueryFileW(hDrop, 0xFFFFFFFFu, NULL, 0);
    for (i = 0; i < n; ++i) {
        UINT len = DragQueryFileW(hDrop, i, NULL, 0);
        wchar_t* w;
        char* u = NULL;
        size_t ulen = 0;
        if (!len) continue;
        w = (wchar_t*)malloc(((size_t)len + 1) * sizeof(wchar_t));
        if (!w) continue;
        if (DragQueryFileW(hDrop, i, w, len + 1)) {
            u = wideToUtf8(w, len, &ulen);
        }
        free(w);
        if (!u) continue;
        if (used + ulen + 2 > cap) {
            size_t ncap = (used + ulen + 2) * 2 + 256;
            char* np = (char*)realloc(out, ncap);
            if (!np) { free(u); break; }
            out = np; cap = ncap;
        }
        memcpy(out + used, u, ulen);
        out[used + ulen] = '\n';
        used += ulen + 1;
        out[used] = '\0';
        free(u);
    }
    ReleaseStgMedium(&stg);
    if (out && !used) { free(out); out = NULL; }
    return out;
}

static int has_lrc_extension(const char* path, size_t len)
{
    static const char ext[] = ".lrc";
    size_t i;
    if (len < 4) return 0;
    for (i = 0; i < 4; ++i) {
        char c = path[len - 4 + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != ext[i]) return 0;
    }
    return 1;
}

/* 列表里是否至少有一个 .lrc */
static int drop_has_lrc(const char* list)
{
    const char* p = list;
    while (p && *p) {
        const char* e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (has_lrc_extension(p, len)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* 只留 .lrc 的那些行（原地过滤） */
static void drop_filter_lrc(char* list)
{
    char* r = list;
    char* w = list;
    while (*r) {
        char* e = strchr(r, '\n');
        size_t len = e ? (size_t)(e - r) : strlen(r);
        if (has_lrc_extension(r, len)) {
            if (w != r) memmove(w, r, len);
            w += len;
            *w++ = '\n';
        }
        if (!e) break;
        r = e + 1;
    }
    *w = '\0';
}

static ULONG STDMETHODCALLTYPE dt_AddRef(IDropTarget* This)
{
    DropWrap* w = (DropWrap*)This;
    return (ULONG)InterlockedIncrement(&w->ref);
}

static ULONG STDMETHODCALLTYPE dt_Release(IDropTarget* This)
{
    DropWrap* w = (DropWrap*)This;
    LONG n = InterlockedDecrement(&w->ref);
    /* 对象在静态数组里、永不 free；引用到 0 也只留着槽位等下次重新初始化 */
    return (ULONG)(n > 0 ? n : 0);
}

static HRESULT STDMETHODCALLTYPE dt_QueryInterface(IDropTarget* This, REFIID riid, void** ppv)
{
    DropWrap* w = (DropWrap*)This;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropTarget)) {
        *ppv = w;
        InterlockedIncrement(&w->ref);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static void drop_clear_wrap(DropWrap* w)
{
    if (w->files) { free(w->files); w->files = NULL; }
    w->ours = 0;
}

static HRESULT STDMETHODCALLTYPE dt_DragEnter(IDropTarget* This, IDataObject* pDataObj,
                                              DWORD grfKeyState, POINTL pt, DWORD* pdwEffect)
{
    DropWrap* w = (DropWrap*)This;
    char* files = drop_paths_from_dataobj(pDataObj);
    drop_clear_wrap(w);
    if (files && drop_has_lrc(files)) {
        w->ours = 1;
        w->files = files;
        if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
        return S_OK;
    }
    free(files);
    w->ours = 0;
    if (w->orig) return w->orig->lpVtbl->DragEnter(w->orig, pDataObj, grfKeyState, pt, pdwEffect);
    return E_UNEXPECTED;
}

static HRESULT STDMETHODCALLTYPE dt_DragOver(IDropTarget* This, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect)
{
    DropWrap* w = (DropWrap*)This;
    if (w->ours) {
        if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
        return S_OK;
    }
    if (w->orig) return w->orig->lpVtbl->DragOver(w->orig, grfKeyState, pt, pdwEffect);
    return E_UNEXPECTED;
}

static HRESULT STDMETHODCALLTYPE dt_DragLeave(IDropTarget* This)
{
    DropWrap* w = (DropWrap*)This;
    if (w->ours) { drop_clear_wrap(w); return S_OK; }
    if (w->orig) return w->orig->lpVtbl->DragLeave(w->orig);
    return E_UNEXPECTED;
}

#define IDT_DROP_TIMER 0x4C53u

/* 发送扩展绑定的快捷键 Ctrl+Alt+Shift+L，触发 action → JS 的 takeDroppedPaths() 取路径。
 * 只在用户拖放之后才发（启动/轮询时不发任何按键）；keybd_event 是系统级输入，要求 Audacity 在前台。 */
static void dt_send_action_shortcut(HWND hwnd)
{
    if (!hwnd) return;
    if (GetForegroundWindow() != hwnd) {
        SetForegroundWindow(hwnd);
        Sleep(40);
    }
    if (GetForegroundWindow() != hwnd) {
        MessageBoxW(hwnd,
                    L"已收到 LRC 歌词文件。\n\n由于窗口没有焦点，自动导入未触发。\n请先点一下 Audacity 窗口，然后按 Ctrl+Alt+Shift+L 导入。",
                    L"LRC 歌词导入", MB_OK | MB_ICONINFORMATION);
        return;
    }
    keybd_event(VK_CONTROL, 0, 0, 0); Sleep(10);
    keybd_event(VK_MENU, 0, 0, 0); Sleep(10);
    keybd_event(VK_SHIFT, 0, 0, 0); Sleep(40);
    keybd_event('L', 0, 0, 0); Sleep(20);
    keybd_event('L', 0, KEYEVENTF_KEYUP, 0); Sleep(10);
    keybd_event(VK_SHIFT, 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
}

static void CALLBACK dt_drop_timer_proc(HWND hwnd, UINT msg, UINT_PTR id, DWORD now)
{
    DropWrap* w = drop_find_active(hwnd);
    (void)msg; (void)now;
    KillTimer(hwnd, id);
    if (w) w->timerArmed = 0;
    dt_send_action_shortcut(hwnd);
}

static HRESULT STDMETHODCALLTYPE dt_Drop(IDropTarget* This, IDataObject* pDataObj,
                                         DWORD grfKeyState, POINTL pt, DWORD* pdwEffect)
{
    DropWrap* w = (DropWrap*)This;
    if (w->ours && w->files) {
        drop_filter_lrc(w->files);            /* 只导入 .lrc，同批其它文件忽略 */
        free(g_dt_pending);
        g_dt_pending = w->files;
        g_dt_pendingAt = GetTickCount64();
        w->files = NULL;
        w->ours = 0;
        if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
        /* Drop 里不直接做动作（OLE 还在回调栈里）——用定时器回到 Qt 事件循环再发快捷键 */
        {
            HWND th = w->hwnd ? w->hwnd : GetActiveWindow();
            if (th && SetTimer(th, IDT_DROP_TIMER, 20, dt_drop_timer_proc)) w->timerArmed = 1;
        }
        return S_OK;
    }
    if (w->orig) return w->orig->lpVtbl->Drop(w->orig, pDataObj, grfKeyState, pt, pdwEffect);
    return E_UNEXPECTED;
}

/* ---------------------------------------------------------------------------------
 *  窗口轮询（GUI 线程）：只处理真正的 Qt 主窗口；欢迎页/对话框不算候选。
 * ------------------------------------------------------------------------------- */

static DropWrap* drop_find_active(HWND hwnd)
{
    int i;
    for (i = 0; i < DROP_MAX_WRAPS; ++i) {
        if (g_dt_wraps[i].active && g_dt_wraps[i].hwnd == hwnd) return &g_dt_wraps[i];
    }
    return NULL;
}

static int drop_hwnd_is_active(HWND hwnd)
{
    return drop_find_active(hwnd) != NULL;
}

static HWND drop_first_active_hwnd(void)
{
    int i;
    for (i = 0; i < DROP_MAX_WRAPS; ++i) {
        if (g_dt_wraps[i].active) return g_dt_wraps[i].hwnd;
    }
    return NULL;
}

/* 槽位复用条件：未 active 且我们的引用计数确实已经归零（没有 OLE/Qt 侧的外部引用）。
 * 只要 externals 还持有指针（例如正在拖放中的一个引用），该槽位就不能被 memset 复用。 */
static DropWrap* drop_find_free(void)
{
    int i;
    for (i = 0; i < DROP_MAX_WRAPS; ++i) {
        if (!g_dt_wraps[i].active && g_dt_wraps[i].ref == 0) return &g_dt_wraps[i];
    }
    return NULL;
}

static void drop_clear_all_pending(void)
{
    free(g_dt_pending); g_dt_pending = NULL; g_dt_pendingAt = 0;
}

/* 取消登记。
 *   - 窗口仍有效、属性仍指向我们、且 RevokeDragDrop 成功：
 *       立刻把 Qt 原 IDropTarget 重新 RegisterDragDrop 回去（先恢复，再释放我们持有的 orig 引用）；
 *       原对象自己（Qt 持有的）那份引用还在，OLE 的重新注册会再 AddRef 一次，之后我们再 Release 自己那一份。
 *   - 窗口有效但属性已经指向别处（Qt 自己重新注册了新的 target）：
 *       绝不 RevokeDragDrop / 不覆盖 —— 只释放我们自己持有的 orig 引用并清状态。
 *   - 窗口已不在：OLE 的那份引用随窗口走，只清理我们自己的引用。
 * 另外清掉还没触发的「Drop→快捷键」定时器。 */
static void drop_unregister_wrap(DropWrap* w)
{
    HRESULT hrRevoke = S_OK;
    if (!w->active) return;

    if (IsWindow(w->hwnd)) {
        IDropTarget* cur = (IDropTarget*)GetPropW(w->hwnd, L"OleDropTargetInterface");
        KillTimer(w->hwnd, IDT_DROP_TIMER);    /* 未触发的拖放快捷键定时器一并清掉（无论对象是否还是我们） */
        if (cur == (IDropTarget*)w) {
            hrRevoke = RevokeDragDrop(w->hwnd);
            if (FAILED(hrRevoke)) {
                return;     /* 撤销没成功：保持原样，不要动引用（避免 OLE 仍持有我们时清掉对象） */
            }
            if (w->orig) {
                /* 先恢复 Qt 原对象，然后再释放我们持有的 orig 引用 */
                RegisterDragDrop(w->hwnd, w->orig);
            }
        }
    }

    drop_clear_wrap(w);
    w->timerArmed = 0;
    if (w->orig) {
        w->orig->lpVtbl->Release(w->orig);     /* 释放我们的 AddRef（恢复注册后 OLE 已重新 AddRef） */
        w->orig = NULL;
    }
    w->hwnd = NULL;
    w->active = 0;
    if (w->ref > 0) w->lpVtbl->Release((IDropTarget*)w);   /* 释放我们自己的那份引用，让 ref 归零后才能复用槽位 */
}

static void drop_unregister_all(void)
{
    int i;
    for (i = 0; i < DROP_MAX_WRAPS; ++i) {
        if (g_dt_wraps[i].active) drop_unregister_wrap(&g_dt_wraps[i]);
    }
}

/* 候选：本进程的可见顶层 Qt 窗口，标题含 "Audacity"（主窗口标题形如
 * "Audacity 4.0" / "工程名 * - Audacity 4.0"），且已经有 OleDropTargetInterface。
 * 欢迎窗口标题是「欢迎使用」/ "Welcome" 不含 Audacity；About 等对话框也没有这个属性。 */
static int drop_is_candidate(HWND h, IDropTarget** outProp)
{
    DWORD pid = 0;
    wchar_t cls[64];
    wchar_t title[256];
    IDropTarget* prop;

    if (!IsWindowVisible(h)) return 0;
    if (GetWindow(h, GW_OWNER) != NULL) return 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return 0;
    cls[0] = 0;
    GetClassNameW(h, cls, 63);
    if (wcsncmp(cls, L"Qt", 2) != 0) return 0;
    title[0] = 0;
    GetWindowTextW(h, title, 255);
    if (wcsstr(title, L"Audacity") == NULL) return 0;
    prop = (IDropTarget*)GetPropW(h, L"OleDropTargetInterface");
    if (!prop) return 0;
    if (outProp) *outProp = prop;
    return 1;
}

/* 在一个候选窗口上登记我们的包装对象：AddRef 原对象 → RevokeDragDrop → RegisterDragDrop。 */
static int drop_register_window(HWND hwnd, IDropTarget* orig)
{
    DropWrap* w;
    HRESULT hr;

    if (!orig) return 0;
    w = drop_find_free();
    if (!w) return 0;

    init_drop_vtbl();
    memset(w, 0, sizeof(*w));
    w->lpVtbl = &g_dt_vtbl;
    w->hwnd = hwnd;
    w->orig = orig;
    w->ref = 1;
    w->ours = 0;
    w->files = NULL;
    w->active = 1;
    orig->lpVtbl->AddRef(orig);

    hr = RevokeDragDrop(hwnd);
    if (FAILED(hr)) {
        orig->lpVtbl->Release(orig);
        w->orig = NULL; w->hwnd = NULL; w->active = 0;
        w->ref = 0;                              /* 从未交给 OLE，外部没有引用 → 槽位可复用 */
        return 0;
    }
    hr = RegisterDragDrop(hwnd, (IDropTarget*)w);
    if (FAILED(hr)) {
        RegisterDragDrop(hwnd, orig);       /* 回滚：把 Qt 原对象恢复回去 */
        orig->lpVtbl->Release(orig);
        w->orig = NULL; w->hwnd = NULL; w->active = 0;
        w->ref = 0;
        return 0;
    }
    return 1;
}

/* 一轮轮询（只在 GUI 线程调用，OLE 也在同线程用我们的对象，无需加锁）。
 * 用 EnumThreadWindows 只遍历 GUI 线程自己的顶层窗口，不再每 250ms 扫整个桌面的所有窗口。 */
typedef struct DropPollCtx {
    HWND cand[16];
    IDropTarget* props[16];
    int n;
} DropPollCtx;

static BOOL CALLBACK drop_poll_enum_proc(HWND h, LPARAM lp)
{
    DropPollCtx* c = (DropPollCtx*)lp;
    IDropTarget* prop = NULL;
    if (c->n < 16 && drop_is_candidate(h, &prop)) {
        c->cand[c->n] = h;
        c->props[c->n] = prop;
        c->n++;
    }
    return TRUE;
}

/* 轮询间隔（毫秒）。主窗口出现/OLE 就绪后最多这么久就会被接管。 */
#define DROP_POLL_INTERVAL_MS 250u

static void drop_poll_once(void)
{
    DropPollCtx c;
    int i;

    c.n = 0;
    EnumThreadWindows(GetCurrentThreadId(), drop_poll_enum_proc, (LPARAM)&c);

    /* 已经不在的窗口（或属性指向已变）→ 清理。临时被模态对话框 disable 的窗口不动。 */
    for (i = 0; i < DROP_MAX_WRAPS; ++i) {
        DropWrap* w = &g_dt_wraps[i];
        if (!w->active) continue;
        if (!IsWindow(w->hwnd)) { drop_unregister_wrap(w); continue; }
        {
            IDropTarget* cur = (IDropTarget*)GetPropW(w->hwnd, L"OleDropTargetInterface");
            if (cur != (IDropTarget*)w) drop_unregister_wrap(w);   /* Qt 重注册/撤销了 → 释放重来 */
        }
    }

    /* 候选窗口：没登记的装上去；窗口暂时 disabled（如文件对话框打开）就等，不抢 */
    for (i = 0; i < c.n; ++i) {
        if (drop_find_active(c.cand[i])) continue;         /* 上一轮已经登记且仍有效 */
        if (!IsWindowEnabled(c.cand[i])) continue;
        drop_register_window(c.cand[i], c.props[i]);
    }
}

/* ---------------------------------------------------------------------------------
 *  隐藏 message-only 窗口 + GUI 线程 SetTimer 轮询
 * ------------------------------------------------------------------------------- */

#define DROP_POLL_TIMER_ID 0x4C54u
#define DROP_POLL_CLASS L"LrcImportDropPollWindow"

static HWND g_poll_wnd = NULL;

static LRESULT CALLBACK drop_poll_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER && wp == DROP_POLL_TIMER_ID) {
        drop_poll_once();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* 启动轮询（幂等）。必须在 GUI 线程调用（ModuleInitialize 或扩展动作 dispatch 都在 GUI 线程）。 */
static int drop_timer_start(void)
{
    WNDCLASSW wc;

    if (!g_poll_wnd) {
        ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc = drop_poll_wndproc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = DROP_POLL_CLASS;
        if (!RegisterClassW(&wc)) {
            DWORD err = GetLastError();
            if (err != ERROR_CLASS_ALREADY_EXISTS) return 0;
        }
        g_poll_wnd = CreateWindowExW(0, DROP_POLL_CLASS, L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, NULL, wc.hInstance, NULL);
        if (!g_poll_wnd) return 0;
    }
    SetTimer(g_poll_wnd, DROP_POLL_TIMER_ID, DROP_POLL_INTERVAL_MS, NULL);
    drop_poll_once();
    return 1;
}

static void drop_timer_stop(void)
{
    if (g_poll_wnd) {
        KillTimer(g_poll_wnd, DROP_POLL_TIMER_ID);
        DestroyWindow(g_poll_wnd);
        g_poll_wnd = NULL;
    }
    drop_unregister_all();
    drop_clear_all_pending();
}

/* JS 取走待处理的拖放路径（返回 malloc 的副本，调用方负责 free）；超过 15 秒视为过期。 */
static char* drop_take(void)
{
    char* out = NULL;
    if (g_dt_pending) {
        if (GetTickCount64() - g_dt_pendingAt <= 15000) out = g_dt_pending;
        if (out) { g_dt_pending = NULL; }        /* transferred to caller */
        else { free(g_dt_pending); g_dt_pending = NULL; }
    }
    if (!out) { out = (char*)malloc(1); if (out) out[0] = '\0'; }
    return out;
}

/* =================================================================================
 *  Audacity 4.0.2 原生模块 ABI（和上面的扩展 ABI 共用同一份 lrc_import.dll）
 * =================================================================================
 * 依据 4.0.2 源码：
 *   - src/au3wrap/au3wrapmodule.cpp: Au3WrapModule::onAllInited → ModuleManager::Get().Initialize()
 *   - au3/libraries/au3-utility/ModuleConstants.h:
 *       GetVersionString() 返回宽字符串；ModuleDispatch(type) 的 type：
 *       ModuleInitialize = 0, ModuleTerminate = 1, AppInitialized = 2,
 *       AppQuiting = 3, ProjectInitialized = 4, ProjectClosing = 5
 *   - au3/libraries/au3-module-manager/ModuleManager.cpp:
 *       Load(): 取 "GetVersionString" 比对 major.minor（我们返回 L"4.0.2"）
 *               取 "ModuleDispatch"，调用 ModuleDispatch(ModuleInitialize)，返回非 0 才算成功。
 *   - ModuleManager::FindModules: 读环境变量 AUDACITY_MODULES_PATH（分号分隔的目录）
 *       找 *.dll；还得在配置中启用该模块（ModuleSettings: [Module] lrc_import=1）。
 *
 * ModuleInitialize 时窗口还没出现：只启动 drop_timer_start()（隐藏窗口 + 250ms 轮询），
 * 不弹框、不发按键。等 GUI 事件循环跑起来、真正的主窗口 + OLE drop target 就绪后，
 * drop_poll_once 才去注册（欢迎页/对话框不算候选）。
 */
__declspec(dllexport) const wchar_t* GetVersionString(void)
{
    return L"4.0.2";
}

__declspec(dllexport) int ModuleDispatch(int type)
{
    switch (type) {
    case 0: /* ModuleInitialize */
        drop_timer_start();
        break;
    case 1: /* ModuleTerminate */
        drop_timer_stop();
        break;
    default:
        break;
    }
    return 1;   /* 非 0 表示成功；ModuleInitialize 返回 0 会被 ModuleManager 当成加载失败并弹框 */
}

#ifdef LRC_IMPORT_TEST_HOOKS
/* =================================================================================
 *  仅供回归测试（tests/native_drop_test.c）观察内部状态的只读导出 —— 不是 Audacity ABI。
 *  返回一个静态的 UTF-8 摘要字符串：
 *     wraps=<登记中的包装对象数> refs=<所有槽位 ref 之和>
 *     pending=<待处理路径条数> poll=<1 表示轮询窗口/定时器在跑>
 *  以及当前 hwnd 的属性是否指向我们的包装对象（另一导出）。
 * =============================================================================== */
__declspec(dllexport) const char* lrc_test_drop_state(void)
{
    static char buf[256];
    int i, active = 0, pend = 0, live = 0;
    long refs = 0;
    for (i = 0; i < DROP_MAX_WRAPS; ++i) {
        if (g_dt_wraps[i].active) active++;
        if (g_dt_wraps[i].ref > 0) live++;
        refs += g_dt_wraps[i].ref;
    }
    if (g_dt_pending) { for (i = 0; g_dt_pending[i]; ++i) if (g_dt_pending[i] == '\n') pend++; }
    { int armed = 0; for (i = 0; i < DROP_MAX_WRAPS; ++i) if (g_dt_wraps[i].timerArmed) armed++;
      snprintf(buf, sizeof(buf), "wraps=%d refs=%ld live=%d pending=%d poll=%d timer=%d", active, refs, live, pend, g_poll_wnd != NULL ? 1 : 0, armed); }
    return buf;
}

/* 测试用：给定 hwnd 的属性是否 == 我们的某个包装；返回 1/0。 */
__declspec(dllexport) int lrc_test_is_ours(HWND hwnd)
{
    return drop_find_active(hwnd) != NULL && (IDropTarget*)GetPropW(hwnd, L"OleDropTargetInterface") == (IDropTarget*)drop_find_active(hwnd);
}

/* 测试用：直接调用一轮轮询（不依赖 SetTimer），检查“窗口出现后会自动登记”。 */
__declspec(dllexport) int lrc_test_poll_once(void)
{
    drop_poll_once();
    return 1;
}

#endif /* LRC_IMPORT_TEST_HOOKS */

/* =================================================================================
 *  原生入口
 * ================================================================================= */
__declspec(dllexport) int32_t extension_dispatch_v0(
    const char* call, const ext_value* args, uint32_t arg_count, ext_value* result);

int32_t extension_dispatch_v0(const char* call, const ext_value* args, uint32_t arg_count, ext_value* result)
{
    if (result) result->type = EXT_VALUE_NONE;
    if (!call) return EXT_STATUS_INVALID_ARGUMENT;

    if (strcmp(call, "installDropSupport") == 0) {
        /* 启动 GUI 线程轮询（幂等）：等真正的主窗口 + OLE 就绪后自动接管 drop target。
         * 模块已在启动时调用过的话，这里只是确保一下。 */
        const char* r = drop_timer_start() ? "ok" : "fail";
        setResultString(result, r, strlen(r));
        return EXT_STATUS_OK;
    }

    if (strcmp(call, "takeDroppedPaths") == 0) {
        char* p = drop_take();
        setResultString(result, p ? p : "", p ? strlen(p) : 0);
        free(p);
        return EXT_STATUS_OK;
    }

    if (strcmp(call, "refreshUi") == 0) {
        const char* msgUtf8 = argString(args, arg_count, 0);
        const char* reason = "";
        refreshUi(msgUtf8, &reason);
        setResultString(result, reason, strlen(reason));
        return EXT_STATUS_OK;
    }

    if (strcmp(call, "pickFile") == 0) {
        const char* dirUtf8 = argString(args, arg_count, 0);
        wchar_t* dir = dirUtf8 ? utf8ToWide(dirUtf8) : NULL;
        wchar_t* picked = pickFile(dir);
        size_t len = 0;
        char* utf8 = picked ? wideToUtf8(picked, wcslen(picked), &len) : NULL;
        if (utf8) { setResultString(result, utf8, len); free(utf8); }
        else { setResultString(result, "", 0); }
        free(dir);
        free(picked);
        return EXT_STATUS_OK;
    }

    if (strcmp(call, "readText") == 0) {
        const char* pathUtf8 = argString(args, arg_count, 0);
        wchar_t* path;
        char* text;
        size_t len = 0;
        if (!pathUtf8) return EXT_STATUS_INVALID_ARGUMENT;
        path = utf8ToWide(pathUtf8);
        if (!path) return EXT_STATUS_ERROR;
        text = readTextFile(path, &len);
        free(path);
        if (!text) return EXT_STATUS_ERROR;
        setResultString(result, text, len);
        free(text);
        return EXT_STATUS_OK;
    }

    if (strcmp(call, "ping") == 0) {
        static const char ver[] = "lrc-import-native 1.0.2";
        setResultString(result, ver, sizeof(ver) - 1);
        return EXT_STATUS_OK;
    }

    return EXT_STATUS_UNKNOWN_CALL;
}
