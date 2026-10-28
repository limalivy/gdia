// TSF（Text Services Framework）接入：让输入法把候选/组合 UI 交给应用画。
// 只在真独占全屏、且用户手动开启一次性开关时启用（见 tsf.h）。
#include "tsf.h"

#include <msctf.h>
#include <textstor.h>

#include <cstdio>

#include "gdia.h"

namespace gdia {
namespace tsf {

namespace {

ITfThreadMgr* g_tm = nullptr;
TfClientId g_client = 0;
ITfDocumentMgr* g_dm = nullptr;
ITfContext* g_ctx = nullptr;
TfEditCookie g_editCookie = 0;
ITfUIElementMgr* g_uiMgr = nullptr;
ITfDocumentMgr* g_prevFocus = nullptr;   // AssociateFocus 记录的原焦点
ITfContext* g_ctx2 = nullptr;            // 压在"原文档管理器"里的上下文
TfEditCookie g_cookie2 = 0;
// 输入法用来定位候选/组合窗口的插入点矩形。必须是**有效坐标**：
// 返回屏幕外坐标（-30000）会让输入法判定插入点无效而放弃组合（实测 0 次 SetText）。
static RECT g_caret = {8, 60, 12, 80};
DWORD g_uiCookie = 0;
bool g_inited = false;
HWND g_hwnd = nullptr;

std::wstring g_committed;
std::vector<std::wstring> g_cands;
int g_sel = 0;
bool g_composing = false;

// 候选（ITfCandidateListUIElement）——MinGW 头里没有，按 Windows SDK 的定义补：
// IID = {ea1ea138-19df-11d7-a6d2-00065b84435c}，继承 ITfUIElement。
static const GUID kIID_CandidateList = {
    0xea1ea138, 0x19df, 0x11d7, {0xa6, 0xd2, 0x00, 0x06, 0x5b, 0x84, 0x43, 0x5c}};

MIDL_INTERFACE("ea1ea138-19df-11d7-a6d2-00065b84435c")
ITfCandidateListUIElementLocal : public ITfUIElement {
   public:
    virtual HRESULT STDMETHODCALLTYPE GetString(UINT uIndex, BSTR* pbstr) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCount(UINT* puCount) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSelection(UINT* puIndex) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStringUpdate(UINT uIndex, DWORD dwFlags) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPageIndex(UINT* pIndex, UINT uSize, UINT* puPageCnt) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPageIndex(UINT* pIndex, UINT uPageCnt) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentPage(UINT* puPage) = 0;
};

static int g_storeLog = 0;


static void storeLog(const char* what, size_t a, size_t b) {
    if (g_storeLog >= 40) return;
    ++g_storeLog;
    logf("TSF 存储: %s(%zu, %zu)", what, a, b);
}
static unsigned g_seenMask = 0;   // 位图：记录哪些方法已被调用过（每个只打一次）

static int g_callLog = 0;

// 全量记录（总上限 120 行）：看组合期间输入法到底调用了什么、按什么顺序
static void mark(const char* what, unsigned bit, long a = 0, long b = 0) {
    (void)bit;
    if (g_callLog >= 120) return;
    ++g_callLog;
    logf("存储调用[%d]: %s (a=%ld b=%ld) mask=0x%X", g_callLog, what, a, b, g_seenMask);
}
// 文本或选择变化后必须通知 sink，否则 TSF 缓存的插入点会失效
static void NotifyChangeImpl(ITextStoreACPSink* sink, LONG oldEnd, LONG newEnd) {
    if (!sink) return;
    TS_TEXTCHANGE tc = {};
    tc.acpStart = oldEnd;
    tc.acpOldEnd = oldEnd;
    tc.acpNewEnd = newEnd;
    sink->OnTextChange(0, &tc);
    sink->OnSelectionChange();   // 该接口无参
}
// ---------------- 最小文本存储 ----------------
class TextStore : public ITextStoreACP {
   public:
    TextStore() : m_ref(1) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITextStoreACP)) {
            *ppv = static_cast<ITextStoreACP*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }

    // ITextStoreACP
    STDMETHODIMP AdviseSink(REFIID, IUnknown* sink, DWORD) override {
        if (!sink) return E_INVALIDARG;
        storeLog("AdviseSink", 0, 0);
        if (m_sink) m_sink->Release();
        sink->QueryInterface(IID_ITextStoreACPSink, (void**)&m_sink);
        return S_OK;
    }
    STDMETHODIMP UnadviseSink(IUnknown* sink) override {
        if (m_sink) {
            m_sink->Release();
            m_sink = nullptr;
        }
        return S_OK;
    }
    STDMETHODIMP RequestLock(DWORD flags, HRESULT* phrSession) override {
        if (!phrSession) return E_INVALIDARG;
        mark("RequestLock", 13, (long)flags, m_sink ? 1 : 0);
        const HRESULT hr = m_sink ? m_sink->OnLockGranted(flags) : E_FAIL;
        *phrSession = hr;
        static int lockLog = 0;
        if (lockLog < 12) {
            ++lockLog;
            logf("锁结果: flags=%lu sink=%d OnLockGranted=0x%08lX", (unsigned long)flags,
                 m_sink ? 1 : 0, (unsigned long)hr);
        }
        return S_OK;
    }
    STDMETHODIMP GetStatus(TS_STATUS* st) override {
        mark("GetStatus", 1);
        if (!st) return E_INVALIDARG;
        st->dwDynamicFlags = 0;
        st->dwStaticFlags = 0;
        static int stLog = 0;
        if (stLog < 3) { ++stLog; logf("状态返回: dyn=0 static=0"); }
        return S_OK;
    }
    STDMETHODIMP QueryInsert(LONG, LONG, ULONG, LONG* start, LONG* end) override {
        mark("QueryInsert", 2);
        if (!start || !end) return E_INVALIDARG;
        *start = 0;
        *end = (LONG)m_text.size();
        return S_OK;
    }
    STDMETHODIMP GetSelection(ULONG idx, ULONG count, TS_SELECTION_ACP* sel, ULONG* fetched) override {
        mark("GetSelection", 3, (long)idx, (long)count);
        if (!sel || !fetched) return E_INVALIDARG;
        if (count == 0) return E_INVALIDARG;
        // idx 常见两种取值：0 或 TS_DEFAULT_SELECTION(0xFFFFFFFF)。
        // 后者是"给我默认插入点"的标准请求，必须返回选择区——之前直接回
        // TS_E_NOSELECTION，输入法因此找不到插入点而放弃组合（日志里 a=-1 反复出现）。
        if (idx != 0 && idx != (ULONG)-1 && idx != TS_DEFAULT_SELECTION) return TS_E_NOSELECTION;
        const LONG end = (LONG)m_text.size();
        sel[0].acpStart = end;
        sel[0].acpEnd = end;
        sel[0].style.ase = TS_AE_END;
        sel[0].style.fInterimChar = FALSE;
        *fetched = 1;
        static int selLog = 0;
        if (selLog < 12) {
            ++selLog;
            logf("选择区返回: idx=%ld start=%ld end=%ld", (long)idx, (long)end, (long)end);
        }
        return S_OK;
    }
    STDMETHODIMP SetSelection(ULONG, const TS_SELECTION_ACP*) override { mark("SetSelection", 4); return S_OK; }
    STDMETHODIMP GetText(LONG start, LONG end, WCHAR* plain, ULONG plainReq, ULONG* plainRet,
                         TS_RUNINFO* run, ULONG runReq, ULONG* runRet, LONG* next) override {
        mark("GetText", 5, (long)start, (long)end);
        if (next) *next = (LONG)m_text.size();
        if (runRet) *runRet = 0;
        if (!plain || plainReq == 0) {
            if (plainRet) *plainRet = 0;
            return S_OK;
        }
        const LONG len = (LONG)m_text.size();
        if (start < 0) start = 0;
        if (end < 0 || end > len) end = len;
        ULONG n = (ULONG)(end - start);
        if (n > plainReq) n = plainReq;
        for (ULONG i = 0; i < n; ++i) plain[i] = m_text[(size_t)start + i];
        if (plainRet) *plainRet = n;
        if (run && runReq > 0) {
            run[0].type = TS_RT_PLAIN;
            run[0].uCount = n;
            if (runRet) *runRet = 1;
        }
        return S_OK;
    }
    STDMETHODIMP SetText(DWORD flags, LONG start, LONG end, const WCHAR* text, ULONG len, TS_TEXTCHANGE* change) override {
        mark("SetText", 11, (long)flags, (long)len);
        storeLog("SetText", len, m_text.size());
        const LONG oldLen = (LONG)m_text.size();
        m_text.assign(text ? text : L"", text ? len : 0);
        NotifyChange(oldLen, oldLen, (LONG)m_text.size());
        if (change) {
            change->acpStart = 0;
            change->acpOldEnd = 0;
            change->acpNewEnd = (LONG)m_text.size();
        }
        return S_OK;
    }
    STDMETHODIMP GetFormattedText(LONG, LONG, IDataObject** obj) override {
        if (obj) *obj = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetEmbedded(LONG, REFGUID, REFIID, IUnknown** obj) override {
        if (obj) *obj = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP QueryInsertEmbedded(const GUID*, const FORMATETC*, BOOL* ok) override {
        if (ok) *ok = FALSE;
        return S_OK;
    }
    STDMETHODIMP InsertEmbedded(DWORD, LONG, LONG, IDataObject*, TS_TEXTCHANGE*) override {
        return E_NOTIMPL;
    }
    STDMETHODIMP InsertTextAtSelection(DWORD flags, const WCHAR* text, ULONG len, LONG* start,
                                       LONG* end, TS_TEXTCHANGE* change) override {
        if (!text) return E_INVALIDARG;
        const LONG oldLen = (LONG)m_text.size();
        mark("InsertTextAtSelection", 12, (long)flags, (long)len);
        storeLog("InsertTextAtSelection", len, (size_t)flags);
        m_text.append(text, len);
        if (start) *start = oldLen;
        if (end) *end = (LONG)m_text.size();
        if (change) {
            change->acpStart = oldLen;
            change->acpOldEnd = oldLen;
            change->acpNewEnd = (LONG)m_text.size();
        }
        if (!(flags & TS_IAS_QUERYONLY)) {
            // 视为已提交内容，交给面板
            g_committed.append(text, len);
        }
        NotifyChange(oldLen, oldLen, (LONG)m_text.size());
        return S_OK;
    }
    STDMETHODIMP InsertEmbeddedAtSelection(DWORD, IDataObject*, LONG*, LONG*, TS_TEXTCHANGE*) override {
        return E_NOTIMPL;
    }
    STDMETHODIMP RequestSupportedAttrs(DWORD, ULONG, const TS_ATTRID*) override { return S_OK; }
    STDMETHODIMP RequestAttrsAtPosition(LONG, ULONG, const TS_ATTRID*, DWORD) override { return S_OK; }
    STDMETHODIMP RequestAttrsTransitioningAtPosition(LONG, ULONG, const TS_ATTRID*, DWORD) override {
        return S_OK;
    }
    STDMETHODIMP FindNextAttrTransition(LONG, LONG, ULONG, const TS_ATTRID*, DWORD, LONG* next, BOOL* found,
                                        LONG* offset) override {
        if (next) *next = 0;
        if (found) *found = FALSE;
        if (offset) *offset = 0;
        return S_OK;
    }
    STDMETHODIMP RetrieveRequestedAttrs(ULONG, TS_ATTRVAL*, ULONG* fetched) override {
        if (fetched) *fetched = 0;
        return S_OK;
    }
    STDMETHODIMP GetEndACP(LONG* acp) override {
        mark("GetEndACP", 6);
        if (!acp) return E_INVALIDARG;
        *acp = (LONG)m_text.size();
        return S_OK;
    }
    STDMETHODIMP GetActiveView(TsViewCookie* vc) override {
        mark("GetActiveView", 7);
        if (!vc) return E_INVALIDARG;
        *vc = 1;
        return S_OK;
    }
    STDMETHODIMP GetACPFromPoint(TsViewCookie, const POINT*, DWORD, LONG* acp) override {
        if (acp) *acp = 0;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetTextExt(TsViewCookie, LONG, LONG, RECT* rc, BOOL* clipped) override {
        mark("GetTextExt", 8);
        if (!rc) return E_INVALIDARG;
        // 用面板里的搜索框位置（由 overlay 每帧更新）：给输入法一个有效的插入点，
        // 否则它会认为无法插入而根本不开始组合。
        *rc = g_caret;
        if (clipped) *clipped = FALSE;
        return S_OK;
    }
    STDMETHODIMP GetScreenExt(TsViewCookie, RECT* rc) override {
        mark("GetScreenExt", 9);
        if (!rc) return E_INVALIDARG;
        if (g_hwnd) {
            GetClientRect(g_hwnd, rc);
        } else {
            rc->left = 0;
            rc->top = 0;
            rc->right = 1920;
            rc->bottom = 1080;
        }
        return S_OK;
    }
    STDMETHODIMP GetWnd(TsViewCookie, HWND* wnd) override {
        mark("GetWnd", 10);
        if (!wnd) return E_INVALIDARG;
        *wnd = g_hwnd;
        return S_OK;
    }

    void ClearText() { m_text.clear(); }

    void NotifyChange(LONG oldEnd, LONG oldNew, LONG newEnd) { NotifyChangeImpl(m_sink, oldEnd, newEnd); }
    const std::wstring& Text() const { return m_text; }
    void Clear() { m_text.clear(); }

   private:
    LONG m_ref;
    ITextStoreACPSink* m_sink = nullptr;
    std::wstring m_text;
};



TextStore* g_store = nullptr;

// ---------------- UI 元素 sink：抑制系统候选窗口 ----------------
class UiSink : public ITfUIElementSink {
   public:
    UiSink() : m_ref(1) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfUIElementSink)) {
            *ppv = static_cast<ITfUIElementSink*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }

    STDMETHODIMP BeginUIElement(DWORD id, BOOL* show) override {
        if (show) *show = FALSE;   // ★ 告诉输入法"候选 UI 我自己画"
        logf("TSF: BeginUIElement id=%lu → 已请求抑制系统候选窗口", (unsigned long)id);
        if (g_uiMgr) {
            ITfUIElement* el = nullptr;
            if (SUCCEEDED(g_uiMgr->GetUIElement(id, &el)) && el) {
                BSTR desc = nullptr;
                if (SUCCEEDED(el->GetDescription(&desc)) && desc) {
                    logf("TSF: 元素描述=%ls", desc);
                    SysFreeString(desc);
                } else {
                    logf("TSF: 元素无描述");
                }
                el->Release();
            }
        }
        ReadCandidates(id);
        return S_OK;
    }
    STDMETHODIMP UpdateUIElement(DWORD id) override {
        ReadCandidates(id);
        return S_OK;
    }
    STDMETHODIMP EndUIElement(DWORD id) override {
        g_cands.clear();
        g_sel = 0;
        g_composing = false;
        commitStoreText();   // 组合结束 → 把最终文本交给面板
        return S_OK;
    }

   private:
    void ReadCandidates(DWORD id) {
        if (!g_uiMgr) return;
        ITfUIElement* el = nullptr;
        if (FAILED(g_uiMgr->GetUIElement(id, &el)) || !el) return;
        ITfCandidateListUIElementLocal* cand = nullptr;
        if (SUCCEEDED(el->QueryInterface(kIID_CandidateList,
                                         (void**)&cand)) &&
            cand) {
            UINT count = 0;
            cand->GetCount(&count);
            g_cands.clear();
            for (UINT i = 0; i < count && i < 9; ++i) {
                BSTR s = nullptr;
                if (SUCCEEDED(cand->GetString(i, &s)) && s) {
                    g_cands.push_back(std::wstring(s, SysStringLen(s)));
                    SysFreeString(s);
                }
            }
            UINT sel = 0;
            if (SUCCEEDED(cand->GetSelection(&sel))) g_sel = (int)sel;
            g_composing = !g_cands.empty();
            logf("TSF: 候选 %zu 个（选中 %d）", g_cands.size(), g_sel);
            cand->Release();
        }
        el->Release();
    }
    LONG m_ref;
};

UiSink* g_sink = nullptr;

}  // namespace

static bool makeFlagPath(wchar_t* path, const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!n) return false;
    wcscat_s(path, MAX_PATH, L"\\GDIA\\");
    wcscat_s(path, MAX_PATH, name);
    return true;
}

// 持久开关 + 崩溃保险：
//   tsf_on.txt 存在 → 启用；同时写 tsf_armed.txt 标记"本次已启用"。
//   正常退出（DLL 卸载）时删除标记；若上次是强制重启/崩溃，标记仍在 →
//   本次自动禁用一次（并把标记清掉），避免卡死后开机再进同一个坑。
bool enabledByFlag() {
    wchar_t on[MAX_PATH] = {}, armed[MAX_PATH] = {};
    if (!makeFlagPath(on, L"tsf_on.txt") || !makeFlagPath(armed, L"tsf_armed.txt")) return false;
    if (GetFileAttributesW(on) == INVALID_FILE_ATTRIBUTES) return false;

    if (GetFileAttributesW(armed) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(armed);
        logf("TSF: 上次未正常退出（检测到 armed 标记）→ 本次禁用 TSF");
        return false;
    }
    HANDLE h = CreateFileW(armed, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    logf("TSF: 开关存在，本次启用（已写 armed 标记）");
    return true;
}

// DLL 正常卸载时调用：删掉 armed 标记，表示这次是干净退出
void clearArmedMarker() {
    wchar_t armed[MAX_PATH] = {};
    if (!makeFlagPath(armed, L"tsf_armed.txt")) return;
    DeleteFileW(armed);
}

bool init(HWND hwnd) {
    if (g_inited) return true;
    g_hwnd = hwnd;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    logf("TSF: CoInitializeEx hr=0x%08lX", (unsigned long)hr);

    hr = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfThreadMgr,
                          (void**)&g_tm);
    if (FAILED(hr) || !g_tm) {
        logf("TSF: CoCreateInstance 失败 hr=0x%08lX", (unsigned long)hr);
        return false;
    }
    hr = g_tm->Activate(&g_client);
    logf("TSF: Activate hr=0x%08lX client=%lu", (unsigned long)hr, (unsigned long)g_client);

    if (FAILED(g_tm->CreateDocumentMgr(&g_dm)) || !g_dm) {
        logf("TSF: CreateDocumentMgr 失败");
        return false;
    }
    g_store = new TextStore();
    hr = g_dm->CreateContext(g_client, 0, g_store, &g_ctx, &g_editCookie);
    if (FAILED(hr) || !g_ctx) {
        logf("TSF: CreateContext 失败 hr=0x%08lX", (unsigned long)hr);
        return false;
    }
    if (SUCCEEDED(g_tm->QueryInterface(IID_ITfUIElementMgr, (void**)&g_uiMgr)) && g_uiMgr) {
        logf("TSF: 拿到 ITfUIElementMgr");
        ITfSource* src = nullptr;
        // 规范做法：UI 元素 sink 由 ITfUIElementMgr 上的 ITfSource 订阅
        if (SUCCEEDED(g_uiMgr->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
            g_sink = new UiSink();
            hr = src->AdviseSink(IID_ITfUIElementSink, g_sink, &g_uiCookie);
            logf("TSF: AdviseSink(UI 元素) hr=0x%08lX cookie=%lu", (unsigned long)hr,
                 (unsigned long)g_uiCookie);
            src->Release();
        } else {
            logf("TSF: 拿不到 ITfSource");
        }
    } else {
        logf("TSF: 拿不到 ITfUIElementMgr");
    }

    g_inited = true;
    logf("TSF: 初始化完成");
    return true;
}

bool activate() {
    if (!g_inited || !g_dm) return false;

    // 第一次激活时，先把窗口"原有"的文档管理器接过来（prev 非空说明窗口本来就有）。
    // 之前我们用自己的 dm 替换它，但输入法的组合仍发生在原有那套里——
    // 正确做法是把我们的上下文**压进原有的文档管理器**，让它成为顶层的编辑上下文。
    ITfDocumentMgr* target = g_dm;
    if (!g_prevFocus) {
        ITfDocumentMgr* prev = nullptr;
        if (SUCCEEDED(g_tm->AssociateFocus(g_hwnd, nullptr, &prev)) && prev) {
            g_prevFocus = prev;
            logf("TSF: 接管窗口原有文档管理器 %p", (void*)prev);
        }
    }
    if (g_prevFocus) {
        if (!g_ctx2) {
            const HRESULT hrc =
                g_prevFocus->CreateContext(g_client, 0, g_store, &g_ctx2, &g_cookie2);
            logf("TSF: 在原管理器里建上下文 hr=0x%08lX ctx=%p", (unsigned long)hrc, (void*)g_ctx2);
        }
        if (g_ctx2) {
            g_prevFocus->Push(g_ctx2);
            target = g_prevFocus;
        }
    } else {
        g_dm->Push(g_ctx);
    }

    HRESULT hr = g_tm->AssociateFocus(g_hwnd, target, nullptr);
    logf("TSF: AssociateFocus hr=0x%08lX target=%s", (unsigned long)hr,
         target == g_dm ? "自建" : "原有");
    hr = g_tm->SetFocus(target);
    logf("TSF: SetFocus hr=0x%08lX", (unsigned long)hr);
    return SUCCEEDED(hr);
}

void deactivate() {
    if (!g_inited || !g_tm) return;
    if (g_prevFocus && g_ctx2) g_prevFocus->Pop(g_cookie2);
    g_tm->SetFocus(nullptr);
    g_cands.clear();
    g_sel = 0;
    g_composing = false;
}

bool ready() { return g_inited; }

// 焦点守卫：窗口原本就关联着别的文档管理器（AssociateFocus 返回的 prev 非空），
// 游戏/系统随时可能把焦点抢回去。每帧校验一次，被抢走就重新关联，
// 否则输入法的组合会跑到别的上下文里（表现为"键被吃掉但文字不出现"）。
void ensureFocus() {
    if (!g_inited || !g_tm || !g_dm || !g_hwnd) return;
    ITfDocumentMgr* cur = nullptr;
    if (SUCCEEDED(g_tm->GetFocus(&cur))) {
        ITfDocumentMgr* want = g_prevFocus ? g_prevFocus : g_dm;
        if (cur != want) {
            if (cur) cur->Release();
            if (g_prevFocus && g_ctx2) g_prevFocus->Push(g_ctx2); else g_dm->Push(g_ctx);
            ITfDocumentMgr* prev = nullptr;
            const HRESULT hr = g_tm->AssociateFocus(g_hwnd, want, &prev);
            if (prev) prev->Release();
            g_tm->SetFocus(want);
            static int relog = 0;
            if (relog < 10) {
                ++relog;
                logf("TSF: 焦点被抢走 → 重新关联 hr=0x%08lX（第 %d 次）", (unsigned long)hr, relog);
            }
            return;
        }
        if (cur) cur->Release();
    }
}

// 当前输入法是否处于中文（native）模式。用来判断"打字没反应"到底是
// 我们的接管有问题，还是输入法当时就在英文模式（那样根本不会组合）。
int imeState() {
    HIMC ctx = ImmGetContext(g_hwnd);
    if (!ctx) return 0;   // 拿不到上下文
    const BOOL open = ImmGetOpenStatus(ctx);
    DWORD conv = 0, sent = 0;
    ImmGetConversionStatus(ctx, &conv, &sent);
    ImmReleaseContext(g_hwnd, ctx);
    if (!open) return 1;                       // 输入法关闭（纯英文）
    if (conv & IME_CMODE_NATIVE) return 3;     // 中文
    return 2;                                  // 打开但英文
}

void setCaretRect(int x, int y) {
    g_caret.left = x;
    g_caret.top = y;
    g_caret.right = x + 2;
    g_caret.bottom = y + 20;
}

// 组合中的文本（拼音串）。TSF 会把组合串写进我们的文本存储，直接读出来给面板显示。
std::wstring compositionText() {
    if (!g_store) return std::wstring();
    return g_store->Text();
}

// 取走"已提交"的文本：组合结束（EndUIElement）时把存储里的最终文本交出去。
std::wstring takeCommitted() {
    std::wstring out;
    out.swap(g_committed);
    return out;
}

void commitStoreText() {
    if (!g_store) return;
    const std::wstring s = g_store->Text();
    if (!s.empty()) g_committed += s;
    g_store->Clear();
    logf("TSF: 提交 %zu 个字符", s.size());
}

std::vector<std::wstring> candidates() { return g_cands; }
int selection() { return g_sel; }
bool composing() { return g_composing; }

}  // namespace tsf
}  // namespace gdia
