$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.cpp')
$t = Get-Content $f -Raw
$n = 0

# 1) 存储里记录调用轨迹 + 暴露当前文本（拼音/已提交）
$old1 = @'
   private:
    LONG m_ref;
    ITextStoreACPSink* m_sink = nullptr;
    std::wstring m_text;
};
'@
$new1 = @'
    const std::wstring& Text() const { return m_text; }
    void Clear() { m_text.clear(); }

   private:
    LONG m_ref;
    ITextStoreACPSink* m_sink = nullptr;
    std::wstring m_text;
};

static int g_storeLog = 0;
static void storeLog(const char* what, size_t a, size_t b) {
    if (g_storeLog >= 40) return;
    ++g_storeLog;
    logf("TSF 存储: %s(%zu, %zu)", what, a, b);
}
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, $new1); $n++

# 2) AdviseSink / RequestLock 打点
$t = $t.Replace(@'
    STDMETHODIMP AdviseSink(REFIID, IUnknown* sink, DWORD) override {
        if (!sink) return E_INVALIDARG;
'@, @'
    STDMETHODIMP AdviseSink(REFIID, IUnknown* sink, DWORD) override {
        if (!sink) return E_INVALIDARG;
        storeLog("AdviseSink", 0, 0);
'@); $n++

# 3) SetText / InsertTextAtSelection 打点
$t = $t.Replace(@'
    STDMETHODIMP SetText(DWORD, LONG, LONG, const WCHAR* text, ULONG len, TS_TEXTCHANGE* change) override {
        m_text.assign(text ? text : L"", text ? len : 0);
'@, @'
    STDMETHODIMP SetText(DWORD, LONG, LONG, const WCHAR* text, ULONG len, TS_TEXTCHANGE* change) override {
        storeLog("SetText", len, m_text.size());
        m_text.assign(text ? text : L"", text ? len : 0);
'@); $n++

$t = $t.Replace(@'
        const LONG oldLen = (LONG)m_text.size();
        // 提交的文本走这里；组合中的文本（TS_IAS_QUERYONLY 不退）也先记下来展示
        m_text.append(text, len);
'@, @'
        const LONG oldLen = (LONG)m_text.size();
        storeLog("InsertTextAtSelection", len, (size_t)flags);
        m_text.append(text, len);
'@); $n++

# 4) 组合状态与"提交"判定
$old5 = @'
bool ready() { return g_inited; }

std::wstring takeCommitted() {
    std::wstring out;
    out.swap(g_committed);
    if (g_store) g_store->ClearText();
    return out;
}
'@
$new5 = @'
bool ready() { return g_inited; }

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
'@
if (-not $t.Contains($old5)) { throw "锚点5" }
$t = $t.Replace($old5, $new5); $n++

# 5) EndUIElement 时提交
$t = $t.Replace(@'
    STDMETHODIMP EndUIElement(DWORD id) override {
        g_cands.clear();
        g_sel = 0;
        g_composing = false;
        return S_OK;
    }
'@, @'
    STDMETHODIMP EndUIElement(DWORD id) override {
        g_cands.clear();
        g_sel = 0;
        g_composing = false;
        commitStoreText();   // 组合结束 → 把最终文本交给面板
        return S_OK;
    }
'@); $n++

# 6) 声明 commitStoreText
$t = $t.Replace(@'
void deactivate();
'@, @'
void deactivate();

// 把文本存储里当前内容当作"已提交"交出去（组合结束时调用）
void commitStoreText();
'@); $n++
Set-Content $f -Value $t -Encoding utf8 -NoNewline
"tsf.cpp: 应用 $n 处"

# 7) 头文件补 compositionText
$h = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.h')
$th = Get-Content $h -Raw
$th = $th.Replace(@'
// 已提交的文本（UTF-16）。取走并清空。
std::wstring takeCommitted();
'@, @'
// 已提交的文本（UTF-16）。取走并清空。
std::wstring takeCommitted();

// 组合中的文本（拼音串），用于面板自绘
std::wstring compositionText();

// 把存储内容当作已提交文本交出去
void commitStoreText();
'@)
Set-Content $h -Value $th -Encoding utf8 -NoNewline
"tsf.h 已更新"