// SPDX-License-Identifier: MIT
// Shell-extension test harness: loads lcshellext.dll directly, drives the
// Root IExplorerCommand + cascade exactly like Explorer would (Initialize,
// GetTitle/GetFlags/GetState, EnumSubCommands, Invoke) against temp files.
// No Explorer involvement. Usage: shell_harness.exe <dll> <workdir>
// Exit 0 = all checks pass; prints PASS/FAIL lines and SHELLTEST_OK.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <initguid.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

MIDL_INTERFACE("85075acf-231f-40ea-9610-d26b7b58f638")
ILcInitializeCommand : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Initialize(IShellItemArray* psiItemArray) = 0;
};

// {969644E8-1059-40CD-AB05-3AFE777D855D}
static const GUID kClsid = {
    0x969644e8, 0x1059, 0x40cd, {0xab, 0x05, 0x3a, 0xfe, 0x77, 0x7d, 0x85, 0x5d}};
static const IID kIidInit = {
    0x85075acf, 0x231f, 0x40ea, {0x96, 0x10, 0xd2, 0x6b, 0x7b, 0x58, 0xf6, 0x38}};

static int g_fail = 0;
static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        ++g_fail;
}

// ---- Minimal IShellItemArray over real IShellItems -------------------------
class ShellItemArray final : public IShellItemArray {
public:
    explicit ShellItemArray(std::vector<IShellItem*>&& items) : items_(std::move(items)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IShellItemArray) {
            *ppv = static_cast<IShellItemArray*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        if (--refs_ == 0) {
            for (auto* i : items_)
                i->Release();
            delete this;
            return 0;
        }
        return refs_;
    }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* count) override
    {
        if (!count)
            return E_POINTER;
        *count = static_cast<DWORD>(items_.size());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetItemAt(DWORD index, IShellItem** item) override
    {
        if (!item)
            return E_POINTER;
        if (index >= items_.size())
            return E_INVALIDARG;
        *item = items_[index];
        (*item)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE BindToHandler(IBindCtx*, REFGUID, REFIID, void**) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyStore(GETPROPERTYSTOREFLAGS, REFIID, void**) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyDescriptionList(REFPROPERTYKEY, REFIID,
                                                         void**) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetAttributes(SIATTRIBFLAGS, SFGAOF, SFGAOF* attribs) override
    {
        if (!attribs)
            return E_POINTER;
        *attribs = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumItems(IEnumShellItems**) override { return E_NOTIMPL; }

private:
    long refs_ = 1;
    std::vector<IShellItem*> items_;
};

static IShellItemArray* make_array(const std::wstring& path)
{
    IShellItem* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item)
        return nullptr;
    std::vector<IShellItem*> items;
    items.push_back(item);
    return new ShellItemArray(std::move(items));
}

static std::wstring title_of(IExplorerCommand* cmd, IShellItemArray* arr)
{
    LPWSTR name = nullptr;
    if (FAILED(cmd->GetTitle(arr, &name)))
        return L"<error>";
    std::wstring t = name ? name : L"";
    CoTaskMemFree(name);
    return t;
}

static std::string narrow(const std::wstring& w)
{
    return std::string(w.begin(), w.end());
}

static bool file_exists(const std::wstring& p)
{
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Invoke launches the app via ShellExecute (async): poll up to ~10 s.
static bool wait_exists(const std::wstring& p)
{
    for (int i = 0; i < 100; ++i) {
        if (file_exists(p))
            return true;
        Sleep(100);
    }
    return false;
}

static bool files_equal(const std::wstring& a, const std::wstring& b)
{
    auto slurp = [](const std::wstring& p, std::string& out) {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        char buf[8192];
        DWORD got = 0;
        bool ok = true;
        while (ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
            if (got == 0)
                break;
            out.append(buf, got);
        }
        CloseHandle(h);
        return ok;
    };
    std::string x, y;
    return slurp(a, x) && slurp(b, y) && x == y;
}

static bool wait_equal(const std::wstring& a, const std::wstring& b)
{
    for (int i = 0; i < 100; ++i) {
        if (files_equal(a, b))
            return true;
        Sleep(100);
    }
    return false;
}

typedef HRESULT(STDMETHODCALLTYPE* DllGetClassObjectFn)(REFCLSID, REFIID, void**);

static IExplorerCommand* make_root(IClassFactory* factory)
{
    IExplorerCommand* cmd = nullptr;
    if (FAILED(factory->CreateInstance(nullptr, IID_IExplorerCommand,
                                       reinterpret_cast<void**>(&cmd))) ||
        !cmd)
        return nullptr;
    return cmd;
}

// Enumerates the cascade for `target`; returns subcommands by title.
struct Cascade {
    IExplorerCommand* root = nullptr;
    std::vector<IExplorerCommand*> items;
    std::vector<std::wstring> titles;
};

static bool open_cascade(IClassFactory* factory, const std::wstring& target, Cascade& out)
{
    out.root = make_root(factory);
    if (!out.root)
        return false;
    IShellItemArray* arr = make_array(target);
    if (!arr)
        return false;
    ILcInitializeCommand* init = nullptr;
    if (SUCCEEDED(out.root->QueryInterface(kIidInit, reinterpret_cast<void**>(&init))) && init) {
        init->Initialize(arr);
        init->Release();
    }
    // Explorer calls GetTitle/GetState (with the array) before EnumSubCommands.
    title_of(out.root, arr);
    IEnumExplorerCommand* en = nullptr;
    if (FAILED(out.root->EnumSubCommands(&en)) || !en) {
        arr->Release();
        return false;
    }
    IExplorerCommand* item = nullptr;
    while (en->Next(1, &item, nullptr) == S_OK && item) {
        ILcInitializeCommand* sub_init = nullptr;
        if (SUCCEEDED(item->QueryInterface(kIidInit, reinterpret_cast<void**>(&sub_init))) &&
            sub_init) {
            sub_init->Initialize(arr);
            sub_init->Release();
        }
        out.titles.push_back(title_of(item, arr));
        out.items.push_back(item);
        item = nullptr;
    }
    en->Release();
    arr->Release();
    return true;
}

static void close_cascade(Cascade& c)
{
    for (auto* i : c.items)
        i->Release();
    c.items.clear();
    if (c.root)
        c.root->Release();
    c.root = nullptr;
}

static IExplorerCommand* find_by_title(Cascade& c, const std::wstring& want)
{
    for (size_t i = 0; i < c.items.size(); ++i)
        if (c.titles[i] == want)
            return c.items[i];
    return nullptr;
}

static HRESULT invoke(IExplorerCommand* cmd, const std::wstring& target)
{
    IShellItemArray* arr = make_array(target);
    if (!arr)
        return E_FAIL;
    ILcInitializeCommand* init = nullptr;
    if (SUCCEEDED(cmd->QueryInterface(kIidInit, reinterpret_cast<void**>(&init))) && init) {
        init->Initialize(arr);
        init->Release();
    }
    HRESULT hr = cmd->Invoke(arr, nullptr);
    std::printf("  invoke hr=0x%08lX\n", static_cast<unsigned long>(hr));
    arr->Release();
    return hr;
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::printf("usage: shell_harness.exe <lcshellext.dll> <workdir>\n");
        return 2;
    }
    wchar_t dllpath[MAX_PATH * 2] = L"";
    MultiByteToWideChar(CP_ACP, 0, argv[1], -1, dllpath, MAX_PATH * 2);
    wchar_t workdir[MAX_PATH * 2] = L"";
    MultiByteToWideChar(CP_ACP, 0, argv[2], -1, workdir, MAX_PATH * 2);
    const std::wstring dir(workdir);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        std::printf("FAIL CoInitialize 0x%08lX\n", hr);
        return 1;
    }
    HMODULE dll = LoadLibraryW(dllpath);
    check(dll != nullptr, "LoadLibrary lcshellext.dll");
    if (!dll)
        return 1;
    auto get_class_object =
        reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(dll, "DllGetClassObject"));
    check(get_class_object != nullptr, "DllGetClassObject present");
    IClassFactory* factory = nullptr;
    check(get_class_object &&
              SUCCEEDED(get_class_object(kClsid, IID_IClassFactory,
                                         reinterpret_cast<void**>(&factory))) &&
              factory,
          "ClassFactory created");
    if (!factory)
        return 1;

    // ---- Archive cascade (zip + lcp + tar + tar.gz): extract verbs present
    const wchar_t* archives[] = {L"demo.zip", L"demo.lcp", L"hello.tar", L"hello.tar.gz"};
    for (const wchar_t* name : archives) {
        const std::wstring target = dir + L"\\" + name;
        Cascade c;
        char label[256];
        std::snprintf(label, sizeof(label), "cascade opens for %s", narrow(name).c_str());
        check(open_cascade(factory, target, c), label);
        if (!c.root)
            continue;
        EXPCMDFLAGS flags = ECF_DEFAULT;
        check(SUCCEEDED(c.root->GetFlags(&flags)) && (flags & ECF_HASSUBCOMMANDS),
              "root is cascade (ECF_HASSUBCOMMANDS)");
        std::wstring stem = name;
        std::size_t dot = stem.rfind(L'.');
        if (dot != std::string::npos && name[0] != L'.') {
            // tar.gz: stem is "hello.tar" for the folder name in WinRAR style
            stem = stem.substr(0, dot);
        }
        const std::wstring want_here = L"Extract Here";
        const std::wstring want_to = L"Extract to \"" + stem + L"\\\"";
        bool has_here = false, has_to = false, has_open = false;
        for (auto& t : c.titles) {
            has_here |= t == want_here;
            has_to |= t == want_to;
            has_open |= t == L"Open with LightCompressor";
        }
        std::snprintf(label, sizeof(label), "%s: Extract Here present", narrow(name).c_str());
        check(has_here, label);
        std::snprintf(label, sizeof(label), "%s: Extract to present", narrow(name).c_str());
        check(has_to, label);
        std::snprintf(label, sizeof(label), "%s: Open present on archive", narrow(name).c_str());
        check(has_open, label);
        close_cascade(c);
    }

    // ---- Plain file cascade: compress verbs, no extract verbs visible
    {
        Cascade c;
        check(open_cascade(factory, dir + L"\\note.txt", c), "cascade opens for plain file");
        if (c.root) {
            bool has_lcp = false, has_zip = false, has_extract = false;
            IShellItemArray* arr = make_array(dir + L"\\note.txt");
            for (size_t i = 0; i < c.items.size(); ++i) {
                has_lcp |= c.titles[i] == L"Compress to \"note.lcp\"";
                has_zip |= c.titles[i] == L"Compress to \"note.zip\"";
                EXPCMDSTATE st = ECS_ENABLED;
                c.items[i]->GetState(arr, TRUE, &st);
                if (st != ECS_HIDDEN &&
                    (c.titles[i] == L"Extract Here" || c.titles[i].rfind(L"Extract to", 0) == 0))
                    has_extract = true;
            }
            if (arr)
                arr->Release();
            check(has_lcp, "plain file: Compress to \"note.lcp\" present");
            check(has_zip, "plain file: Compress to \"note.zip\" present");
            check(!has_extract, "plain file: no visible extract verbs");
        }
        close_cascade(c);
    }

    // ---- Invoke: Extract Here on the zip copy (writes next to archive)
    {
        const std::wstring target = dir + L"\\here\\demo.zip";
        Cascade c;
        if (open_cascade(factory, target, c)) {
            auto* cmd = find_by_title(c, L"Extract Here");
            check(cmd != nullptr, "zip: found Extract Here to invoke");
            if (cmd)
                check(SUCCEEDED(invoke(cmd, target)), "zip: Invoke Extract Here");
        }
        close_cascade(c);
        check(wait_equal(dir + L"\\here\\hello.txt", dir + L"\\hello.txt"),
              "zip: Extract Here output matches original");
    }

    // ---- Invoke: Extract to "demo\" on the lcp copy
    {
        const std::wstring target = dir + L"\\to\\demo.lcp";
        Cascade c;
        if (open_cascade(factory, target, c)) {
            auto* cmd = find_by_title(c, L"Extract to \"demo\\\"");
            check(cmd != nullptr, "lcp: found Extract to to invoke");
            if (cmd)
                check(SUCCEEDED(invoke(cmd, target)), "lcp: Invoke Extract to");
        }
        close_cascade(c);
        check(wait_equal(dir + L"\\to\\demo\\hello.txt", dir + L"\\hello.txt"),
              "lcp: Extract to output matches original");
    }

    // ---- Invoke: Compress to "note.lcp" on the plain file
    {
        const std::wstring target = dir + L"\\note.txt";
        Cascade c;
        if (open_cascade(factory, target, c)) {
            auto* cmd = find_by_title(c, L"Compress to \"note.lcp\"");
            check(cmd != nullptr, "plain: found Compress to .lcp to invoke");
            if (cmd)
                check(SUCCEEDED(invoke(cmd, target)), "plain: Invoke Compress to note.lcp");
        }
        close_cascade(c);
        check(wait_exists(dir + L"\\note.lcp"), "plain: note.lcp created next to source");
    }

    // ---- Invoke: Compress to "demo.zip" ON demo.zip must create a new
    // file ("demo (1).zip"), never overwrite/corrupt the source zip.
    {
        const std::wstring target = dir + L"\\demo.zip";
        Cascade c;
        if (open_cascade(factory, target, c)) {
            auto* cmd = find_by_title(c, L"Compress to \"demo.zip\"");
            check(cmd != nullptr, "zip-on-zip: found Compress to demo.zip");
            if (cmd)
                check(SUCCEEDED(invoke(cmd, target)), "zip-on-zip: Invoke Compress to demo.zip");
        }
        close_cascade(c);
        check(wait_exists(dir + L"\\demo (1).zip"),
              "zip-on-zip: 'demo (1).zip' created instead of overwriting");
        check(files_equal(dir + L"\\demo.zip", dir + L"\\here\\demo.zip"),
              "zip-on-zip: source demo.zip unchanged");
    }

    factory->Release();
    FreeLibrary(dll);
    CoUninitialize();
    if (g_fail == 0)
        std::printf("SHELLTEST_OK\n");
    else
        std::printf("SHELLTEST_FAIL %d checks failed\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
