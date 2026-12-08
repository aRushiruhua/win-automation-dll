// ================================================================
//  msaa_ops.cpp — Microsoft Active Accessibility (MSAA) 窗口探测模块
//  基于 COM IAccessible 接口，实现「按路径查找子元素 / 读取属性 / 执行默认操作」。
//
//  编译要求: Windows XP+, C++17
//  依赖: oleacc.lib, ole32.lib, oleaut32.lib
//
//  关键设计:
//    - 使用 GIT (Global Interface Table) 将 IAccessible 接口跨线程 marshaling，
//      因此 Go 侧 cgo 调用可以在任意 OS 线程上安全使用句柄。
//    - 句柄由内部自增表维护，保存 (GIT cookie, childId)，
//      同时支持「复杂子元素（CHILDID_SELF）」与「简单子元素（VT_I4 childId）」。
//
//  路径语法 (path):
//    分隔符默认 "/"，每段按顺序匹配一层子元素。段支持三种写法:
//       #N         按 1-based 索引取第 N 个子元素
//       role=XXX   按角色文本匹配 (忽略大小写)
//       name=XXX   按名称文本匹配 (忽略大小写)
//       XXX        等价于 name=XXX
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <oleacc.h>
#include <objbase.h>

#include <string>
#include <mutex>
#include <map>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <atomic>


#pragma comment(lib, "oleacc.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

// ================================================================
//  导出宏
// ================================================================
#ifdef MSAA_OPS_EXPORTS
#define MSAA_API __declspec(dllexport)
#else
#define MSAA_API __declspec(dllimport)
#endif

// ================================================================
//  错误码
// ================================================================
#define MSAA_OK            0
#define MSAA_ERR_PARAM    -1
#define MSAA_ERR_COM      -2
#define MSAA_ERR_NOT_FOUND -3
#define MSAA_ERR_NO_ACTION -4
#define MSAA_ERR_MEMORY   -5
#define MSAA_ERR_BUFFER   -6

// ================================================================
//  错误信息存储 (v2.0.0: thread_local — 旧版 GetLastError 甚至无锁,
//  并发 Set/Get 会读到悬空 c_str(); thread_local 后无锁且各线程独立)
// ================================================================
static thread_local std::string g_msaaLastError;

static void SetMsaaError(const std::string& msg) {
    g_msaaLastError = msg;
}

static int MsaaError(int code, const std::string& msg) {
    SetMsaaError(msg);
    return code;
}

// ================================================================
//  COM / GIT 初始化 (懒加载, 每线程 + 全局)
//  v2.0.0: g_git 改 atomic 指针 + 进程生命周期常驻 (不再 Release):
//    - GIT (CLSID_StdGlobalInterfaceTable) 是进程级 COM 单例, Release 只是
//      减引用, 无需真正释放; 旧版 MSaaShutdown 里 Release+置空 与并发
//      GetElement/RegisterElement/MSaaRelease 存在 use-after-free 竞态,
//      且 double-Shutdown 时第二个线程会对 nullptr 调 RevokeInterfaceFromGlobal
//    - 发布后不变的 atomic 指针, 所有使用点无锁并发安全
// ================================================================
static std::atomic<IGlobalInterfaceTable*> g_git{ nullptr };
static std::mutex g_gitCreateMutex;          // 仅串行化首次创建
static thread_local bool g_comInited = false;

static bool EnsureComInit() {
    if (!g_comInited) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == RPC_E_CHANGED_MODE || SUCCEEDED(hr)) {
            g_comInited = true;
        } else {
            SetMsaaError("CoInitializeEx failed hr=" + std::to_string((long)hr));
            return false;
        }
    }
    if (g_git.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(g_gitCreateMutex);
    if (!g_git.load(std::memory_order_relaxed)) {
        IGlobalInterfaceTable* git = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_StdGlobalInterfaceTable, nullptr,
                                      CLSCTX_INPROC_SERVER,
                                      IID_IGlobalInterfaceTable,
                                      (void**)&git);
        if (FAILED(hr) || !git) {
            SetMsaaError("CoCreateInstance GIT failed hr=" + std::to_string((long)hr));
            return false;
        }
        g_git.store(git, std::memory_order_release);
    }
    return true;
}

// ================================================================
//  元素引用 / 句柄表
// ================================================================
struct ElementRef {
    DWORD gitCookie;   // GIT 中的 cookie
    long  childId;     // CHILDID_SELF(0) 或 简单子元素 id(>0)
};

static std::mutex g_elemMutex;
static std::map<unsigned int, ElementRef> g_elements;
static unsigned int g_nextHandle = 1;

// 注册 IAccessible -> 返回句柄。调用后 caller 仍拥有 acc 的引用。
static unsigned int RegisterElement(IAccessible* acc, long childId) {
    if (!EnsureComInit()) return 0;
    DWORD cookie = 0;
    HRESULT hr = g_git.load()->RegisterInterfaceInGlobal(acc, IID_IAccessible, &cookie);
    if (FAILED(hr)) {
        SetMsaaError("GIT RegisterInterfaceInGlobal failed hr=" + std::to_string((long)hr));
        return 0;
    }
    ElementRef ref;
    ref.gitCookie = cookie;
    ref.childId = childId;

    std::lock_guard<std::mutex> lock(g_elemMutex);
    unsigned int h = g_nextHandle++;
    g_elements[h] = ref;
    return h;
}

// 取回元素接口（调用方负责 Release），并填充 child VARIANT。
// 返回 false 表示句柄无效。
static bool GetElement(unsigned int handle, IAccessible** outAcc, VARIANT* outChild) {
    ElementRef ref;
    {
        std::lock_guard<std::mutex> lock(g_elemMutex);
        auto it = g_elements.find(handle);
        if (it == g_elements.end()) {
            SetMsaaError("invalid handle");
            return false;
        }
        ref = it->second;
    }
    if (!EnsureComInit()) return false;
    IAccessible* acc = nullptr;
    HRESULT hr = g_git.load()->GetInterfaceFromGlobal(ref.gitCookie, IID_IAccessible, (void**)&acc);
    if (FAILED(hr) || !acc) {
        SetMsaaError("GIT GetInterfaceFromGlobal failed hr=" + std::to_string((long)hr));
        return false;
    }
    *outAcc = acc;
    VariantInit(outChild);
    outChild->vt = VT_I4;
    outChild->lVal = ref.childId;
    return true;
}

// ================================================================
//  字符串辅助
// ================================================================
static std::string WideToUtf8(const wchar_t* w) {
    if (!w) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(n - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static std::string BstrToUtf8(BSTR b) {
    return WideToUtf8((const wchar_t*)b);
}

// UTF-8 -> BSTR (调用方负责 SysFreeString)
static BSTR Utf8ToBstr(const char* s) {
    if (!s) return SysAllocString(L"");
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0) return SysAllocString(L"");
    std::wstring w((size_t)n - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return SysAllocStringLen(w.c_str(), (UINT)w.size());
}

static std::string ToLowerAscii(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

static std::vector<std::string> SplitPath(const char* path, const char* sep) {
    std::vector<std::string> out;
    if (!path || !*path) return out;
    std::string p(path);
    const char* d = (sep && *sep) ? sep : "/";
    size_t pos = 0;
    while ((pos = p.find(d)) != std::string::npos) {
        out.push_back(p.substr(0, pos));
        p.erase(0, pos + strlen(d));
    }
    if (!p.empty()) out.push_back(p);
    return out;
}

// ================================================================
//  属性读取 (内部, 直接操作 IAccessible + child)
// ================================================================
static std::string AccGetName(IAccessible* acc, VARIANT child) {
    BSTR b = nullptr;
    if (FAILED(acc->get_accName(child, &b)) || !b) return std::string();
    std::string s = BstrToUtf8(b);
    SysFreeString(b);
    return s;
}

static std::string AccGetValue(IAccessible* acc, VARIANT child) {
    BSTR b = nullptr;
    if (FAILED(acc->get_accValue(child, &b)) || !b) return std::string();
    std::string s = BstrToUtf8(b);
    SysFreeString(b);
    return s;
}

static std::string AccGetDefaultAction(IAccessible* acc, VARIANT child) {
    BSTR b = nullptr;
    if (FAILED(acc->get_accDefaultAction(child, &b)) || !b) return std::string();
    std::string s = BstrToUtf8(b);
    SysFreeString(b);
    return s;
}

// 角色 id -> 文本
static std::string RoleIdToText(long roleId) {
    wchar_t buf[256] = { 0 };
    UINT rc = GetRoleTextW((DWORD)roleId, buf, 255);
    if (rc == 0) return std::to_string(roleId);
    return WideToUtf8(buf);
}

// 读取角色: 返回 roleId，并把文本写入 text。
static long AccGetRole(IAccessible* acc, VARIANT child, std::string& text) {
    VARIANT v;
    VariantInit(&v);
    if (SUCCEEDED(acc->get_accRole(child, &v))) {
        if (v.vt == VT_I4) {
            long id = v.lVal;
            text = RoleIdToText(id);
            return id;
        }
        if (v.vt == VT_BSTR && v.bstrVal) {
            text = BstrToUtf8(v.bstrVal);
            VariantClear(&v);
            return -1;
        }
        VariantClear(&v);
    }
    text.clear();
    return -1;
}

// 角色文本 -> id (遍历常见 ROLE_SYSTEM_* 范围)
static long RoleTextToId(const std::string& name) {
    std::string target = ToLowerAscii(name);
    wchar_t buf[256] = { 0 };
    for (long id = 0; id <= 0x60; ++id) {
        UINT rc = GetRoleTextW((DWORD)id, buf, 255);
        if (rc == 0) continue;
        if (ToLowerAscii(WideToUtf8(buf)) == target) return id;
    }
    return -1;
}

// 枚举子元素。parent.child 必须是 CHILDID_SELF 才能枚举。
struct RawChild {
    IAccessible* acc;   // 拥有引用
    long         childId;
};

static HRESULT EnumChildren(IAccessible* parent, std::vector<RawChild>& out) {
    long count = 0;
    HRESULT hr = parent->get_accChildCount(&count);
    if (FAILED(hr) || count <= 0) return hr;

    std::vector<VARIANT> vars((size_t)count);
    long obtained = 0;
    hr = AccessibleChildren(parent, 0, count, vars.data(), &obtained);
    if (FAILED(hr)) return hr;

    for (long i = 0; i < obtained; ++i) {
        if (vars[i].vt == VT_DISPATCH && vars[i].pdispVal) {
            IAccessible* child = nullptr;
            if (SUCCEEDED(vars[i].pdispVal->QueryInterface(IID_IAccessible, (void**)&child)) && child) {
                out.push_back({ child, CHILDID_SELF });
            }
            vars[i].pdispVal->Release();
        } else if (vars[i].vt == VT_I4) {
            parent->AddRef();
            out.push_back({ parent, vars[i].lVal });
        }
    }
    return S_OK;
}

// 释放一组 RawChild 的引用
static void ReleaseChildren(std::vector<RawChild>& children) {
    for (auto& c : children) c.acc->Release();
    children.clear();
}

// ================================================================
//  内部: 按路径查找，返回匹配元素的 (acc + childId)。
//  acc 已 AddRef，调用方负责 Release。
// ================================================================
static int FindByPathInternal(IAccessible* root, const char* path, const char* sep,
                              IAccessible** outAcc, long* outChildId) {
    std::vector<std::string> segs = SplitPath(path, sep);
    if (segs.empty()) return MsaaError(MSAA_ERR_PARAM, "empty path");

    // 当前节点: 从 root (CHILDID_SELF) 开始
    IAccessible* curAcc = root;
    curAcc->AddRef();
    long curChildId = CHILDID_SELF;

    for (const auto& seg : segs) {
        if (seg.empty()) continue;

        // 叶子简单元素无法再展开子级
        if (curChildId != CHILDID_SELF) {
            curAcc->Release();
            return MsaaError(MSAA_ERR_NOT_FOUND, "cannot enumerate children of a simple element: " + seg);
        }

        std::vector<RawChild> children;
        HRESULT hr = EnumChildren(curAcc, children);
        if (FAILED(hr)) {
            curAcc->Release();
            return MsaaError(MSAA_ERR_COM, "AccessibleChildren failed hr=" + std::to_string((long)hr));
        }

        // 解析段
        bool byIndex = (seg[0] == '#');
        bool byRole = (seg.rfind("role=", 0) == 0);
        bool byName = (seg.rfind("name=", 0) == 0);
        std::string needle = seg;
        if (byRole || byName) needle = seg.substr(5);
        long idxTarget = -1;
        if (byIndex) idxTarget = atol(seg.c_str() + 1);

        RawChild match = { nullptr, CHILDID_SELF };
        bool found = false;

        if (byIndex) {
            if (idxTarget >= 1 && (size_t)idxTarget <= children.size()) {
                match = children[idxTarget - 1];
                found = true;
            }
        } else if (byRole) {
            std::string want = ToLowerAscii(needle);
            for (auto& c : children) {
                VARIANT vc; vc.vt = VT_I4; vc.lVal = c.childId;
                std::string rtext; AccGetRole(c.acc, vc, rtext);
                if (ToLowerAscii(rtext) == want) { match = c; found = true; break; }
            }
        } else {
            std::string want = ToLowerAscii(needle);
            for (auto& c : children) {
                VARIANT vc; vc.vt = VT_I4; vc.lVal = c.childId;
                if (ToLowerAscii(AccGetName(c.acc, vc)) == want) { match = c; found = true; break; }
            }
        }

        if (!found) {
            ReleaseChildren(children);
            curAcc->Release();
            return MsaaError(MSAA_ERR_NOT_FOUND, "segment not found: " + seg);
        }

        // 未匹配的子元素不保留，匹配的元素转移所有权
        for (auto& c : children) {
            if (c.acc == match.acc && c.childId == match.childId) {
                // 保留引用 (已计入 match)，跳过释放
                continue;
            }
            c.acc->Release();
        }

        // 释放上一层
        curAcc->Release();
        curAcc = match.acc;
        curChildId = match.childId;
    }

    *outAcc = curAcc;
    *outChildId = curChildId;
    return MSAA_OK;
}

// ================================================================
//  导出: 初始化 / 清理 / 错误
// ================================================================
extern "C" MSAA_API int MSaaInit(void) {
    // 初始化不加解锁门禁 — 仅初始化COM, 门禁在各MSAA功能函数入口(同WgcInit/OcrInit约定)
    return EnsureComInit() ? MSAA_OK : MSAA_ERR_COM;
}

extern "C" MSAA_API void MSaaShutdown(void) {
    // v2.0.0: 仅释放元素表 (Revoke 全部注册的 IAccessible)。
    // GIT 本体改为进程常驻不 Release — 见 g_git 声明处注释:
    // 旧版 Release+置空 与并发 GetElement/MSaaRelease 构成 use-after-free,
    // double-Shutdown 时第二线程还会对已置空的 g_git 解引用 (空指针崩溃)。
    // GIT 是 COM 进程级单例, 常驻零成本, 进程退出由 OS 回收。
    IGlobalInterfaceTable* git = g_git.load(std::memory_order_acquire);
    if (!git) return;
    std::lock_guard<std::mutex> lock(g_elemMutex);
    for (auto& kv : g_elements) {
        git->RevokeInterfaceFromGlobal(kv.second.gitCookie);
    }
    g_elements.clear();
}

extern "C" MSAA_API const char* MSaaGetLastError(void) {
    return g_msaaLastError.c_str();
}

// ================================================================
//  导出: 从窗口 / 路径获取句柄
// ================================================================
// 解析 objId 参数: 0 = OBJID_WINDOW(整个窗口, 默认), -4 = OBJID_CLIENT(客户区)
static DWORD ResolveObjId(int objId) {
    if (objId == -4) return OBJID_CLIENT;
    return OBJID_WINDOW;
}

// 按对象 ID 从窗口取根 IAccessible，调用方负责 Release。
static IAccessible* GetRootFromWindow(void* hwnd, int objId) {
    DWORD dwObjId = ResolveObjId(objId);
    IAccessible* acc = nullptr;
    HRESULT hr = AccessibleObjectFromWindow((HWND)hwnd, dwObjId, IID_IAccessible, (void**)&acc);
    if (FAILED(hr) || !acc) {
        SetMsaaError("AccessibleObjectFromWindow failed hr=" + std::to_string((long)hr));
        return nullptr;
    }
    return acc;
}

extern "C" MSAA_API int MSaaRootFromWindow(void* hwnd, int objId, unsigned int* outHandle) {

    if (!hwnd || !outHandle) return MsaaError(MSAA_ERR_PARAM, "null param");
    if (!EnsureComInit()) return MSAA_ERR_COM;

    IAccessible* acc = GetRootFromWindow(hwnd, objId);
    if (!acc) return MSAA_ERR_COM;

    unsigned int h = RegisterElement(acc, CHILDID_SELF);
    acc->Release();
    if (h == 0) return MSAA_ERR_COM;
    *outHandle = h;
    return MSAA_OK;
}

extern "C" MSAA_API int MSaaFindByPath(void* hwnd, int objId, const char* path, const char* sep,
                                       unsigned int* outHandle) {

    if (!hwnd || !outHandle) return MsaaError(MSAA_ERR_PARAM, "null param");
    if (!EnsureComInit()) return MSAA_ERR_COM;

    IAccessible* root = GetRootFromWindow(hwnd, objId);
    if (!root) return MSAA_ERR_COM;

    IAccessible* foundAcc = nullptr;
    long foundChildId = CHILDID_SELF;
    int rc = FindByPathInternal(root, path, sep, &foundAcc, &foundChildId);
    root->Release();
    if (rc != MSAA_OK) return rc;

    unsigned int h = RegisterElement(foundAcc, foundChildId);
    foundAcc->Release();
    if (h == 0) return MSAA_ERR_COM;
    *outHandle = h;
    return MSAA_OK;
}

// ================================================================
//  导出: 属性读取
// ================================================================
static int GetStringProp(unsigned int handle, int prop, char* buf, int bufSize) {
    if (!buf || bufSize <= 0) return MsaaError(MSAA_ERR_BUFFER, "null buffer");
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;
    std::string s;
    switch (prop) {
        case 0: s = AccGetName(acc, child); break;
        case 1: s = AccGetValue(acc, child); break;
        default: s = AccGetDefaultAction(acc, child); break;
    }
    acc->Release();
    if ((int)s.size() >= bufSize) {
        return MsaaError(MSAA_ERR_BUFFER, "buffer too small");
    }
    std::memcpy(buf, s.c_str(), s.size() + 1);
    return MSAA_OK;
}

extern "C" MSAA_API int MSaaGetName(unsigned int handle, char* buf, int bufSize) {

    return GetStringProp(handle, 0, buf, bufSize);
}

extern "C" MSAA_API int MSaaGetValue(unsigned int handle, char* buf, int bufSize) {
    return GetStringProp(handle, 1, buf, bufSize);
}

// 设置元素值 (put_accValue)。仅对支持 ValuePattern 的元素有效（如编辑框）。
extern "C" MSAA_API int MSaaSetValue(unsigned int handle, const char* value) {
    if (!value) return MsaaError(MSAA_ERR_PARAM, "null param");
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;
    BSTR b = Utf8ToBstr(value);
    HRESULT hr = acc->put_accValue(child, b);
    SysFreeString(b);
    acc->Release();
    if (FAILED(hr)) {
        return MsaaError(MSAA_ERR_COM, "put_accValue failed hr=" + std::to_string((long)hr));
    }
    return MSAA_OK;
}

extern "C" MSAA_API int MSaaGetDefaultAction(unsigned int handle, char* buf, int bufSize) {
    return GetStringProp(handle, 2, buf, bufSize);
}

extern "C" MSAA_API int MSaaGetRole(unsigned int handle, long* outRoleId, char* roleName, int roleNameSize) {
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;
    std::string text;
    long id = AccGetRole(acc, child, text);
    acc->Release();
    if (outRoleId) *outRoleId = id;
    if (roleName && roleNameSize > 0) {
        if ((int)text.size() >= roleNameSize) return MsaaError(MSAA_ERR_BUFFER, "roleName buffer too small");
        std::memcpy(roleName, text.c_str(), text.size() + 1);
    }
    return MSAA_OK;
}

extern "C" MSAA_API int MSaaGetLocation(unsigned int handle, long* x, long* y, long* w, long* h) {
    if (!x && !y && !w && !h) return MsaaError(MSAA_ERR_PARAM, "null param");
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;
    long px = 0, py = 0, pw = 0, ph = 0;
    HRESULT hr = acc->accLocation(&px, &py, &pw, &ph, child);
    acc->Release();
    if (FAILED(hr)) return MsaaError(MSAA_ERR_COM, "accLocation failed hr=" + std::to_string((long)hr));
    if (x) *x = px; if (y) *y = py; if (w) *w = pw; if (h) *h = ph;
    return MSAA_OK;
}

// ================================================================
//  导出: 子元素枚举
// ================================================================
extern "C" MSAA_API int MSaaGetChildCount(unsigned int handle, long* outCount) {
    if (!outCount) return MsaaError(MSAA_ERR_PARAM, "null param");
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;
    long count = 0;
    HRESULT hr = S_OK;
    if (child.vt == VT_I4 && child.lVal == CHILDID_SELF) {
        hr = acc->get_accChildCount(&count);
    }
    acc->Release();
    if (FAILED(hr)) return MsaaError(MSAA_ERR_COM, "get_accChildCount failed hr=" + std::to_string((long)hr));
    *outCount = count;
    return MSAA_OK;
}

extern "C" MSAA_API int MSaaGetChild(unsigned int handle, int index, unsigned int* outHandle) {
    if (!outHandle) return MsaaError(MSAA_ERR_PARAM, "null param");
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;

    if (child.vt != VT_I4 || child.lVal != CHILDID_SELF) {
        acc->Release();
        return MsaaError(MSAA_ERR_NOT_FOUND, "simple element has no children");
    }

    std::vector<RawChild> children;
    HRESULT hr = EnumChildren(acc, children);
    if (FAILED(hr)) {
        acc->Release();
        return MsaaError(MSAA_ERR_COM, "AccessibleChildren failed hr=" + std::to_string((long)hr));
    }
    // EnumChildren 内部对每个 child 都 AddRef 了 acc（复杂式转 IAccessible 或 parent AddRef）。
    // 但注意：EnumChildren 里复杂元素是独立 child 指针，简单元素是 parent AddRef。
    // 这里 acc 是外部传入的（GetElement 给的），EnumChildren 对简单元素会额外 AddRef(parent)。
    // 统一处理：结束时释放 acc 引用（对应 GetElement 的一次 AddRef）。

    if (index < 0 || (size_t)index >= children.size()) {
        ReleaseChildren(children);
        acc->Release();
        return MsaaError(MSAA_ERR_NOT_FOUND, "child index out of range");
    }

    RawChild& c = children[index];
    unsigned int h = RegisterElement(c.acc, c.childId);

    ReleaseChildren(children);
    acc->Release();

    if (h == 0) return MSAA_ERR_COM;
    *outHandle = h;
    return MSAA_OK;
}

// ================================================================
//  导出: 默认操作
// ================================================================
extern "C" MSAA_API int MSaaDoDefaultAction(unsigned int handle) {
    IAccessible* acc = nullptr;
    VARIANT child;
    if (!GetElement(handle, &acc, &child)) return MSAA_ERR_PARAM;
    HRESULT hr = acc->accDoDefaultAction(child);
    acc->Release();
    if (FAILED(hr)) {
        return MsaaError(MSAA_ERR_NO_ACTION, "accDoDefaultAction failed hr=" + std::to_string((long)hr));
    }
    return MSAA_OK;
}

// 一步完成: 按路径找到元素并执行默认操作
extern "C" MSAA_API int MSaaDoDefaultActionByPath(void* hwnd, int objId, const char* path, const char* sep) {
    if (!hwnd || !path) return MsaaError(MSAA_ERR_PARAM, "null param");
    if (!EnsureComInit()) return MSAA_ERR_COM;

    IAccessible* root = GetRootFromWindow(hwnd, objId);
    if (!root) return MSAA_ERR_COM;

    IAccessible* foundAcc = nullptr;
    long foundChildId = CHILDID_SELF;
    int rc = FindByPathInternal(root, path, sep, &foundAcc, &foundChildId);
    root->Release();
    if (rc != MSAA_OK) return rc;

    VARIANT child;
    VariantInit(&child);
    child.vt = VT_I4;
    child.lVal = foundChildId;
    HRESULT act = foundAcc->accDoDefaultAction(child);
    foundAcc->Release();
    if (FAILED(act)) {
        return MsaaError(MSAA_ERR_NO_ACTION, "accDoDefaultAction failed hr=" + std::to_string((long)act));
    }
    return MSAA_OK;
}

// ================================================================
//  内部: 整数下标数组 -> 路径字符串 (#N/#N/...)
// ================================================================
static std::string BuildIndexPath(const int* indices, int count) {
    std::string path;
    for (int i = 0; i < count; ++i) {
        if (i > 0) path += "/";
        path += "#" + std::to_string(indices[i]);
    }
    return path;
}

// ================================================================
//  导出: 按整数下标路径查找 / 执行默认操作
//  与 "4/3/2" 等价，但无需手工拼接字符串，Go 侧直接传 []int32。
//  下标为 1-based（第 1 个子元素对应 1）。
// ================================================================
extern "C" MSAA_API int MSaaFindByIndexPath(void* hwnd, int objId, const int* indices, int count,
                                            unsigned int* outHandle) {
    if (!hwnd || !indices || count <= 0 || !outHandle) {
        return MsaaError(MSAA_ERR_PARAM, "null param");
    }
    std::string path = BuildIndexPath(indices, count);
    return MSaaFindByPath(hwnd, objId, path.c_str(), "/", outHandle);
}

extern "C" MSAA_API int MSaaDoDefaultActionByIndexPath(void* hwnd, int objId, const int* indices, int count) {
    if (!hwnd || !indices || count <= 0) {
        return MsaaError(MSAA_ERR_PARAM, "null param");
    }
    std::string path = BuildIndexPath(indices, count);
    return MSaaDoDefaultActionByPath(hwnd, objId, path.c_str(), "/");
}

extern "C" MSAA_API void MSaaRelease(unsigned int handle) {
    ElementRef ref;
    {
        std::lock_guard<std::mutex> lock(g_elemMutex);
        auto it = g_elements.find(handle);
        if (it == g_elements.end()) return;
        ref = it->second;
        g_elements.erase(it);
    }
    IGlobalInterfaceTable* git = g_git.load(std::memory_order_acquire);
    if (git) git->RevokeInterfaceFromGlobal(ref.gitCookie);
}
