/*
 * native_drop_test.c — 原生拖放安装/卸载生命周期的回归测试（纯 Win32，纯 C）
 *
 * 在**测试进程**里创建离屏的假窗口模拟 Audacity 的 Qt 主窗口 / 欢迎页，并用假的
 * IDropTarget 充当 Qt 的 QWindowsOleDropTarget；把 lrc_import.c 用
 * -DLRC_IMPORT_TEST_HOOKS 编译成 DLL（带 lrc_test_* 只读观测导出）后 LoadLibrary 进来，
 * 验证 v1.0.2 的“原生模块启动自动安装”：
 *
 *   1. 只接管“可见、无 owner、类名以 Qt 开头、标题含 Audacity、且已有 OleDropTargetInterface”
 *      的窗口；欢迎页("欢迎使用")、非 Qt 窗口、owned 窗口都不碰。
 *   2. 重复轮询幂等（不会重复 AddRef / 重装）。
 *   3. 非 .lrc（无 CF_HDROP）的 DragEnter/DragOver 原样转发给 Qt 原 target。
 *   4. .lrc 的 DragEnter/Drop 被接住（effect=COPY），进入 pending 队列。
 *   5. ModuleTerminate：撤销后**先把 Qt 原 target 装回去再释放引用**，原对象引用计数回基线，
 *      我们持有/外部未还的引用归零、槽位释放、轮询窗口销毁、pending 清空。
 *   6. 窗口销毁/重建后自动重新接管（重建的窗口用新的 target）。
 *   7. Qt 自己重新注册了新 target（属性已不是我们）：只释放旧状态，绝不能 Revoke/覆盖
 *      新 target；同一轮里应重新包装这个新 target；Terminate 后能恢复成它。
 *   8. ModuleDispatch(0) 启动轮询（poll=1），Terminate 后 poll=0。
 *
 * 编译（MinGW-w64，在项目根目录）：
 *   gcc -std=c11 -O2 -Wall -Wextra -DLRC_IMPORT_TEST_HOOKS -shared -static-libgcc ^
 *       -o build\lrc_import_test.dll native\lrc_import.c -lole32 -loleaut32 -luuid -lshlwapi -luser32 -lshell32
 *   gcc -std=c11 -O2 -Wall -Wextra -municode -o build\native_drop_test.exe tests\native_drop_test.c ^
 *       -lole32 -luuid -lshell32 -luser32
 * 运行：  build\native_drop_test.exe build\lrc_import_test.dll
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <oleidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ---- 被测 DLL 的导出（动态加载） ---- */
typedef const wchar_t* (*fn_version)(void);
typedef int (*fn_mdispatch)(int);
typedef const char* (*fn_state)(void);
typedef int (*fn_is_ours)(HWND);
typedef int (*fn_poll_once)(void);

static HMODULE g_dll;
static fn_version p_version;
static fn_mdispatch p_dispatch;
static fn_state p_state;
static fn_is_ours p_is_ours;
static fn_poll_once p_poll_once;

static int g_pass = 0, g_fail = 0;
static void check(int cond, const char* name)
{
    if (cond) { g_pass++; printf("  ok   %s\n", name); }
    else { g_fail++; printf("  FAIL %s\n", name); }
    fflush(stdout);
}

static int state_int(const char* key)
{
    const char* s = p_state();
    const char* p = strstr(s, key);
    int v = -1;
    if (!p) return -1;
    p += strlen(key);
    if (*p == '=') p++;
    v = atoi(p);
    return v;
}

/* ============================ 假的 IDropTarget ============================ */
typedef struct FakeTarget {
    IDropTargetVtbl* lpVtbl;
    LONG ref;
    int dragEnterCalls, dragOverCalls, dragLeaveCalls, dropCalls;
    DWORD lastEffect;
} FakeTarget;

static HRESULT STDMETHODCALLTYPE ft_QueryInterface(IDropTarget* This, REFIID riid, void** ppv)
{
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropTarget)) { *ppv = This; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE ft_AddRef(IDropTarget* This)
{
    return (ULONG)InterlockedIncrement(&((FakeTarget*)This)->ref);
}
static ULONG STDMETHODCALLTYPE ft_Release(IDropTarget* This)
{
    return (ULONG)InterlockedDecrement(&((FakeTarget*)This)->ref);
}
static HRESULT STDMETHODCALLTYPE ft_DragEnter(IDropTarget* This, IDataObject* d, DWORD k, POINTL pt, DWORD* e)
{
    FakeTarget* f = (FakeTarget*)This; (void)d; (void)k; (void)pt;
    f->dragEnterCalls++; f->lastEffect = DROPEFFECT_MOVE;
    if (e) *e = DROPEFFECT_MOVE;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ft_DragOver(IDropTarget* This, DWORD k, POINTL pt, DWORD* e)
{
    FakeTarget* f = (FakeTarget*)This; (void)k; (void)pt;
    f->dragOverCalls++;
    if (e) *e = DROPEFFECT_MOVE;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ft_DragLeave(IDropTarget* This)
{
    ((FakeTarget*)This)->dragLeaveCalls++; return S_OK;
}
static HRESULT STDMETHODCALLTYPE ft_Drop(IDropTarget* This, IDataObject* d, DWORD k, POINTL pt, DWORD* e)
{
    FakeTarget* f = (FakeTarget*)This; (void)d; (void)k; (void)pt;
    f->dropCalls++;
    if (e) *e = DROPEFFECT_MOVE;
    return S_OK;
}

static IDropTargetVtbl g_ft_vtbl = {
    ft_QueryInterface, ft_AddRef, ft_Release, ft_DragEnter, ft_DragOver, ft_DragLeave, ft_Drop
};

static void fake_init(FakeTarget* f)
{
    memset(f, 0, sizeof(*f));
    f->lpVtbl = &g_ft_vtbl;
    f->ref = 1;
}

/* ============================ 假 IDataObject ============================ */
typedef struct DummyData { IDataObjectVtbl* lpVtbl; } DummyData;
static HRESULT STDMETHODCALLTYPE dd_QueryInterface(IDataObject* This, REFIID riid, void** ppv)
{
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDataObject)) { *ppv = This; return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE dd_AddRef(IDataObject* This) { (void)This; return 1; }
static ULONG STDMETHODCALLTYPE dd_Release(IDataObject* This) { (void)This; return 1; }
static HRESULT STDMETHODCALLTYPE dd_GetData(IDataObject* This, FORMATETC* f, STGMEDIUM* s) { (void)This;(void)f;(void)s; return E_FAIL; }
static HRESULT STDMETHODCALLTYPE dd_GetDataHere(IDataObject* t, FORMATETC* f, STGMEDIUM* s) { (void)t;(void)f;(void)s; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE dd_QueryGetData(IDataObject* This, FORMATETC* f) { (void)This;(void)f; return E_FAIL; }
static HRESULT STDMETHODCALLTYPE dd_GetCanonicalFormatEtc(IDataObject* t, FORMATETC* a, FORMATETC* b) { (void)t;(void)a;(void)b; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE dd_SetData(IDataObject* t, FORMATETC* f, STGMEDIUM* s, WINBOOL r) { (void)t;(void)f;(void)s;(void)r; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE dd_EnumFormatEtc(IDataObject* t, DWORD d, IEnumFORMATETC** e) { (void)t;(void)d;(void)e; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE dd_DAdvise(IDataObject* t, FORMATETC* f, DWORD a, IAdviseSink* s, DWORD* c) { (void)t;(void)f;(void)a;(void)s;(void)c; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE dd_DUnadvise(IDataObject* t, DWORD c) { (void)t;(void)c; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE dd_EnumDAdvise(IDataObject* t, IEnumSTATDATA** e) { (void)t;(void)e; return E_NOTIMPL; }
static IDataObjectVtbl g_dd_vtbl = {
    dd_QueryInterface, dd_AddRef, dd_Release, dd_GetData, dd_GetDataHere, dd_QueryGetData,
    dd_GetCanonicalFormatEtc, dd_SetData, dd_EnumFormatEtc, dd_DAdvise, dd_DUnadvise, dd_EnumDAdvise
};
static DummyData g_dummy = { &g_dd_vtbl };

typedef struct LrcData {
    IDataObjectVtbl* lpVtbl;
    HGLOBAL hdrop;
} LrcData;

static HRESULT STDMETHODCALLTYPE ld_GetData(IDataObject* This, FORMATETC* f, STGMEDIUM* s)
{
    LrcData* d = (LrcData*)This;
    SIZE_T cb;
    HGLOBAL h;
    void *dst, *src;
    if (!f || !s) return E_INVALIDARG;
    if (f->cfFormat != CF_HDROP) return DV_E_FORMATETC;
    cb = GlobalSize(d->hdrop);
    h = GlobalAlloc(GMEM_MOVEABLE, cb);
    if (!h) return E_OUTOFMEMORY;
    dst = GlobalLock(h); src = GlobalLock(d->hdrop);
    memcpy(dst, src, cb);
    GlobalUnlock(d->hdrop); GlobalUnlock(h);
    s->tymed = TYMED_HGLOBAL; s->hGlobal = h; s->pUnkForRelease = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ld_QueryGetData(IDataObject* This, FORMATETC* f)
{
    (void)This;
    return (f && f->cfFormat == CF_HDROP) ? S_OK : DV_E_FORMATETC;
}
static IDataObjectVtbl g_ld_vtbl = {
    dd_QueryInterface, dd_AddRef, dd_Release, ld_GetData, dd_GetDataHere, ld_QueryGetData,
    dd_GetCanonicalFormatEtc, dd_SetData, dd_EnumFormatEtc, dd_DAdvise, dd_DUnadvise, dd_EnumDAdvise
};

static LrcData g_lrcdata;

static int make_lrc_data(LrcData* d, const wchar_t* path)
{
    size_t cb = sizeof(DROPFILES) + (wcslen(path) + 1) * sizeof(wchar_t) + sizeof(wchar_t);
    DROPFILES* df;
    d->lpVtbl = &g_ld_vtbl;
    d->hdrop = GlobalAlloc(GMEM_MOVEABLE, cb);
    if (!d->hdrop) return 0;
    df = (DROPFILES*)GlobalLock(d->hdrop);
    ZeroMemory(df, cb);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wcscpy((wchar_t*)((BYTE*)df + sizeof(DROPFILES)), path);
    GlobalUnlock(d->hdrop);
    return 1;
}

/* ============================ 假窗口 ============================ */
static const wchar_t* CLS_QT = L"Qt6101QWindowIconTest";
static const wchar_t* CLS_OTHER = L"NotQtWindowTest";

static ATOM reg_class(const wchar_t* name)
{
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = name;
    return RegisterClassW(&wc);
}

static HWND make_window(const wchar_t* cls, const wchar_t* title, HWND owner)
{
    return CreateWindowExW(0, cls, title, WS_POPUP | WS_VISIBLE,
                           -30000, -30000, 20, 20, owner, NULL, GetModuleHandleW(NULL), NULL);
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) { printf("usage: native_drop_test <path-to-lrc_import_test.dll>\n"); return 2; }

    if (FAILED(OleInitialize(NULL))) { printf("OleInitialize failed\n"); return 3; }
    g_dll = LoadLibraryW(argv[1]);
    if (!g_dll) { printf("LoadLibrary failed: %lu\n", GetLastError()); return 4; }
    /* FARPROC is generic. Copy its representation into the typed pointer. */
#define RESOLVE(dst, name) do { \
        FARPROC proc = GetProcAddress(g_dll, name); \
        _Static_assert(sizeof(dst) == sizeof(proc), "function pointer size"); \
        memcpy(&(dst), &proc, sizeof(dst)); \
    } while (0)
    RESOLVE(p_version, "GetVersionString");
    RESOLVE(p_dispatch, "ModuleDispatch");
    RESOLVE(p_state, "lrc_test_drop_state");
    RESOLVE(p_is_ours, "lrc_test_is_ours");
    RESOLVE(p_poll_once, "lrc_test_poll_once");
#undef RESOLVE
    if (!p_version || !p_dispatch || !p_state || !p_is_ours || !p_poll_once) {
        printf("missing exports (did you build with -DLRC_IMPORT_TEST_HOOKS?)\n"); return 5;
    }

    printf("== 1. module ABI exports ==\n");
    check(wcscmp(p_version(), L"4.0.2") == 0, "GetVersionString() == L\"4.0.2\"");
    check(GetProcAddress(g_dll, "extension_dispatch_v0") != NULL, "extension_dispatch_v0 still exported (extension ABI kept)");
    check(p_dispatch(0) == 1, "ModuleDispatch(ModuleInitialize) returns non-zero");
    check(state_int("poll") == 1, "ModuleInitialize started the poll window/timer (poll=1)");
    check(state_int("wraps") == 0, "no windows yet -> no wrap installed at startup (poll does not force-install anything)");

    reg_class(CLS_QT);
    reg_class(CLS_OTHER);

    printf("== 2. candidate filtering ==\n");
    FakeTarget fWelcome, fOther, fOwned, fMain;
    HWND mainw2 = NULL;
    fake_init(&fWelcome); fake_init(&fOther); fake_init(&fOwned); fake_init(&fMain);

    HWND welcome = make_window(CLS_QT, L"欢迎使用", NULL);
    HWND other   = make_window(CLS_OTHER, L"Audacity 4.0", NULL);
    HWND ownerParent = make_window(CLS_OTHER, L"owner", NULL);
    HWND owned   = make_window(CLS_QT, L"Audacity 4.0 owned", ownerParent);
    HWND mainw   = make_window(CLS_QT, L"Audacity 4.0", NULL);

    check(SUCCEEDED(RegisterDragDrop(welcome, (IDropTarget*)&fWelcome)), "RegisterDragDrop(welcome, fake)");
    check(SUCCEEDED(RegisterDragDrop(other, (IDropTarget*)&fOther)), "RegisterDragDrop(non-qt, fake)");
    check(SUCCEEDED(RegisterDragDrop(owned, (IDropTarget*)&fOwned)), "RegisterDragDrop(owned, fake)");
    check(SUCCEEDED(RegisterDragDrop(mainw, (IDropTarget*)&fMain)), "RegisterDragDrop(main, fake)");

    check(GetPropW(mainw, L"OleDropTargetInterface") == (HANDLE)&fMain, "RegisterDragDrop sets OleDropTargetInterface (as on Windows/Qt)");

    p_poll_once();
    check(p_is_ours(mainw) == 1, "real main window (Qt class, title contains Audacity, has OleDropTargetInterface) is wrapped");
    check(p_is_ours(welcome) == 0, "welcome dialog (title 欢迎使用) is NOT wrapped");
    check(p_is_ours(other) == 0, "non-Qt window is NOT wrapped");
    check(p_is_ours(owned) == 0, "owned Qt window is NOT wrapped");
    check(state_int("wraps") == 1, "exactly 1 active wrap");
    check(GetPropW(welcome, L"OleDropTargetInterface") == (HANDLE)&fWelcome, "welcome's Qt target untouched");

    printf("== 3. idempotent polling ==\n");
    {
        long refs1 = state_int("refs");
        p_poll_once(); p_poll_once();
        check(state_int("wraps") == 1 && state_int("refs") == refs1, "repeat poll: no new wrap, refs unchanged");
        check(p_is_ours(mainw) == 1, "still ours after repeated polls");
    }

    printf("== 4. non-LRC / non-file drag is forwarded to Qt original ==\n");
    {
        IDropTarget* me = (IDropTarget*)GetPropW(mainw, L"OleDropTargetInterface");
        DWORD eff = 0;
        check(me != NULL && me != (IDropTarget*)&fMain, "window property now points to our wrapper");
        me->lpVtbl->DragEnter(me, (IDataObject*)&g_dummy, MK_LBUTTON, (POINTL){0, 0}, &eff);
        check(fMain.dragEnterCalls == 1 && eff == DROPEFFECT_MOVE, "DragEnter forwarded to Qt target (and its effect returned)");
        me->lpVtbl->DragOver(me, MK_LBUTTON, (POINTL){0, 0}, &eff);
        check(fMain.dragOverCalls == 1 && eff == DROPEFFECT_MOVE, "DragOver forwarded to Qt target");
        me->lpVtbl->DragLeave(me);
        check(fMain.dragLeaveCalls == 1, "DragLeave forwarded to Qt target");
        me->lpVtbl->Drop(me, (IDataObject*)&g_dummy, MK_LBUTTON, (POINTL){0, 0}, &eff);
        check(fMain.dropCalls == 1, "Drop of non-file data forwarded to Qt target");
    }

    printf("== 5. LRC drop is accepted, pending queue filled ==\n");
    {
        IDropTarget* me = (IDropTarget*)GetPropW(mainw, L"OleDropTargetInterface");
        DWORD eff = 0;
        make_lrc_data(&g_lrcdata, L"C:\\test\\song.lrc");
        me->lpVtbl->DragEnter(me, (IDataObject*)&g_lrcdata, MK_LBUTTON, (POINTL){0, 0}, &eff);
        check(eff == DROPEFFECT_COPY, "LRC DragEnter -> DROPEFFECT_COPY");
        int before = fMain.dragEnterCalls;
        me->lpVtbl->DragOver(me, MK_LBUTTON, (POINTL){0, 0}, &eff);
        check(eff == DROPEFFECT_COPY, "LRC DragOver -> DROPEFFECT_COPY (Qt target not involved)");
        check(fMain.dragEnterCalls == before, "Qt target NOT called for LRC drop");
        me->lpVtbl->Drop(me, (IDataObject*)&g_lrcdata, MK_LBUTTON, (POINTL){0, 0}, &eff);
        check(eff == DROPEFFECT_COPY, "LRC Drop -> DROPEFFECT_COPY");
        check(state_int("pending") == 1, "pending queue has the dropped lrc path (pending=1)");
        check(state_int("timer") == 1, "Drop armed the 20ms shortcut timer (timer=1, not yet fired in this test)");
        check(fMain.dropCalls == 1, "Qt target not called for LRC drop");
    }

    printf("== 6. ModuleTerminate: restore Qt target before releasing, all clean ==\n");
    {
        LONG base = fMain.ref;   /* not exact baseline; only compare after termination below */
        (void)base;
        check(p_dispatch(1) == 1, "ModuleDispatch(ModuleTerminate) returns non-zero");
        check(p_is_ours(mainw) == 0, "wrap gone after terminate");
        check(GetPropW(mainw, L"OleDropTargetInterface") == (HANDLE)&fMain, "Qt original IDropTarget restored (property points to fake again)");
        check(state_int("wraps") == 0 && state_int("live") == 0 && state_int("refs") == 0, "all wraps cleaned: wraps=0 live=0 refs=0");
        check(state_int("pending") == 0, "pending queue cleared on terminate");
        check(state_int("timer") == 0, "never-fired Drop shortcut timer killed on terminate (timer=0)");
        check(state_int("poll") == 0, "poll window destroyed on terminate");
        {
            /* 恢复后的 fake 可通过 OLE 正常被调用：说明 RegisterDragDrop 恢复成功 */
            IDropTarget* orig = (IDropTarget*)GetPropW(mainw, L"OleDropTargetInterface");
            DWORD eff = 0;
            orig->lpVtbl->DragOver(orig, MK_LBUTTON, (POINTL){0, 0}, &eff);
            check(eff == DROPEFFECT_MOVE && fMain.dragOverCalls == 2, "restored Qt target receives DragOver again");
        }
    }

    printf("== 7. window recreated: new window is picked up automatically ==\n");
    {
        check(p_dispatch(0) == 1 && state_int("poll") == 1, "ModuleDispatch(ModuleInitialize) restarts poll");
        FakeTarget fMain2; fake_init(&fMain2);
        mainw2 = make_window(CLS_QT, L"新工程 * - Audacity 4.0", NULL);
        RegisterDragDrop(mainw2, (IDropTarget*)&fMain2);
        p_poll_once();
        check(p_is_ours(mainw2) == 1, "new main window (title pattern '工程名 * - Audacity 4.0') is wrapped");
        check(p_is_ours(mainw) == 1, "still-alive old main window is also a candidate again and reused (wraps both)");
        check(state_int("wraps") == 2, "both valid main-type windows wrapped -> wraps=2");
        p_dispatch(1);
        check(p_is_ours(mainw2) == 0 && GetPropW(mainw2, L"OleDropTargetInterface") == (HANDLE)&fMain2, "terminate restores the new window's Qt target too");
    }

    printf("== 8. Qt re-registers its own target (property changed) ==\n");
    {
        p_dispatch(0);
        p_poll_once();      /* mainw still valid and has fMain -> wraps again */
        check(p_is_ours(mainw) == 1, "original main window wrapped again");
        {   /* 先制造一个未触发的 Drop 快捷键定时器，再模拟 Qt 重注册：清理必须 KillTimer */
            IDropTarget* me = (IDropTarget*)GetPropW(mainw, L"OleDropTargetInterface");
            LrcData ld; make_lrc_data(&ld, L"C:\\test\\timer.lrc");
            DWORD te = 0;
            me->lpVtbl->DragEnter(me, (IDataObject*)&ld, MK_LBUTTON, (POINTL){0, 0}, &te);
            me->lpVtbl->Drop(me, (IDataObject*)&ld, MK_LBUTTON, (POINTL){0, 0}, &te);
            check(state_int("timer") == 1, "drop arms shortcut timer (timer=1) before Qt re-register");
        }
        /* Simulate Qt重新注册：撤销我们（RevokeDragDrop）并注册它自己的新对象 */
        check(SUCCEEDED(RevokeDragDrop(mainw)), "simulate: RevokeDragDrop by Qt");
        FakeTarget fQtNew; fake_init(&fQtNew);
        check(SUCCEEDED(RegisterDragDrop(mainw, (IDropTarget*)&fQtNew)), "simulate: Qt registers a NEW target");
        check(GetPropW(mainw, L"OleDropTargetInterface") == (HANDLE)&fQtNew, "property now points to Qt's new target");
        p_poll_once();
        check(p_is_ours(mainw) == 1, "after Qt re-register, poll wraps the NEW target");
        check(GetPropW(mainw, L"OleDropTargetInterface") != (HANDLE)&fQtNew, "our wrapper took over from the new target");
        printf("     [state] %s\n", p_state());
        check(state_int("wraps") == 2 && state_int("live") == 2, "old wrap slot released (no leak) - back to the 2 live windows");
        check(state_int("timer") == 0, "stale Drop timer of the replaced wrapper was killed (timer=0)");
        p_dispatch(1);
        check(GetPropW(mainw, L"OleDropTargetInterface") == (HANDLE)&fQtNew, "terminate restores Qt's NEW target (not the old one)");
    }

    printf("== 9. window destroyed while wrapped ==\n");
    {
        p_dispatch(0);
        p_poll_once();
        check(p_is_ours(mainw) == 1, "wrapped before destroy");
        DestroyWindow(mainw);
        p_poll_once();
        printf("     [state] %s\n", p_state());
        check(state_int("wraps") == 1, "destroyed window -> its wrap deactivated; the other live window stays wrapped (wraps=1)");
        check(p_is_ours(mainw2) == 1, "other live main window still wrapped after the first was destroyed");
        /* 被销毁的槽位若仍被外部持有引用（ref>0），不得被复用：再建窗口后它必须分到别的槽位 */
        {
            HWND mainw3 = make_window(CLS_QT, L"另一个 - Audacity 4.0", NULL);
            FakeTarget fMain3; fake_init(&fMain3);
            RegisterDragDrop(mainw3, (IDropTarget*)&fMain3);
            p_poll_once();
            check(p_is_ours(mainw3) == 1, "new window gets a DIFFERENT slot (slot with lingering external ref not reused)");
            check(state_int("wraps") == 2, "wraps=2 (mainw2 + mainw3), destroyed slot stays inactive");
            check(p_is_ours(mainw2) == 1, "mainw2 wrapper untouched (its ref not clobbered)");
        }
        p_dispatch(1);
        check(state_int("poll") == 0, "terminate after destroy ok, poll=0");
        check(state_int("wraps") == 0 && state_int("live") <= 1, "terminate cleans active wraps; lingering-ref slot still not reused");
    }

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    OleUninitialize();
    return g_fail ? 1 : 0;
}
