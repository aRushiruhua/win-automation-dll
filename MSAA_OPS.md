# MSAA 窗口探测模块 (msaa_ops)

基于 Microsoft Active Accessibility (MSAA) 的 COM `IAccessible` 接口，实现「按路径查找子元素 / 读取属性 / 执行默认操作」，从同一个 `opencv_findimage.dll` 导出。

## 技术方案

- **MSAA 接口**: 通过 `AccessibleObjectFromWindow` 获取窗口的 `IAccessible` 对象，遍历其子元素树。
- **GIT 跨线程 marshaling**: 使用全局接口表把 `IAccessible` 注册为 cookie，句柄内部保存 `(GIT cookie, childId)`。因此 Go 侧 cgo 在任意 OS 线程都能安全使用句柄，无需处理 COM apartment 线程亲和性。
- **句柄管理**: `unsigned int` 句柄由内部自增表维护，用 `MSaaRelease` 释放。
- **简单/复杂子元素**: 同时支持 CHILDID_SELF 复杂子元素（独立 `IAccessible`）与 VT_I4 简单子元素（依赖父对象 + childId）。

依赖: `oleacc.lib`, `ole32.lib`, `oleaut32.lib`（CMakeLists.txt 已链接），不依赖 OpenCV。

## 编译

`msaa_ops.cpp` 已加入 `CMakeLists.txt` 的 `SOURCES`，编译时自动定义 `MSAA_OPS_EXPORTS` 宏，无需手动配置。

---

## 通用约定

### 返回值

所有带返回 `int` 的函数：
- `0` — 成功
- `<0` — 失败（调用 `MSaaGetLastError()` 获取详情）

### 错误码常量

| 常量 | 值 | 含义 |
|------|-----|------|
| `MSAA_OK` | 0 | 成功 |
| `MSAA_ERR_PARAM` | -1 | 参数错误（空指针、非法句柄等） |
| `MSAA_ERR_COM` | -2 | COM/获取接口失败 |
| `MSAA_ERR_NOT_FOUND` | -3 | 路径段未找到 / 下标越界 |
| `MSAA_ERR_NO_ACTION` | -4 | 元素不支持默认操作 |
| `MSAA_ERR_MEMORY` | -5 | 内存错误 |
| `MSAA_ERR_BUFFER` | -6 | 输出缓冲区太小 |

### 句柄 handle

`unsigned int` 类型，Go 中对应 `uintptr`。通过 `MSaaRootFromWindow` / `MSaaFindByPath` / `MSaaGetChild` 获取，用 `MSaaRelease(handle)` 释放。

### 窗口句柄 hwnd

`void*` 类型，Go 中对应 `uintptr`（Win32 `HWND`）。

### 路径语法 path

路径用分隔符逐层匹配子元素，`sep` 传 `NULL` 时默认 `/`。每段支持三种写法：

| 写法 | 含义 | 示例 |
|------|------|------|
| `#N` | 按 1-based 下标取第 N 个子元素 | `#3` |
| `role=XXX` | 按角色文本匹配（忽略大小写） | `role=push button` |
| `name=XXX` | 按名称匹配（忽略大小写） | `name=确定` |
| `XXX` | 等价于 `name=XXX` | `确定` |

注意：简单子元素（VT_I4）是叶子节点，无法继续枚举其子级；路径恰好停在简单元素上没问题，但若尝试在它下面继续匹配会返回 `MSAA_ERR_NOT_FOUND`。

---

## API 详解

### MSaaInit — 初始化 COM + GIT

```
函数签名: int MSaaInit(void)
  参数:   无
  返回值: 0=成功, MSAA_ERR_COM=失败
  说明:   COM/GIT 采用懒加载，每个导出函数首次调用时会自动初始化，
          因此通常无需手动调用。仅在希望预先完成初始化时使用。
```

### MSaaShutdown — 释放所有资源

```
函数签名: void MSaaShutdown(void)
  参数:   无
  返回值: 无
  说明:   释放所有元素句柄与 GIT。调用后句柄全部失效。
```

### MSaaGetLastError — 获取最后错误描述

```
函数签名: const char* MSaaGetLastError(void)
  参数:   无
  返回值: const char* — 静态错误字符串指针
  说明:   获取最近一次 MSAA 函数失败的错误详情
```

```go
errMsg := findimage.MSaaGetLastError()
```

---

### MSaaRootFromWindow — 获取窗口根元素

```
函数签名: int MSaaRootFromWindow(void* hwnd, int objId, unsigned int* outHandle)
  参数:
    hwnd      — 目标窗口句柄 (Go: uintptr)
    objId     — 对象 ID: 0=OBJID_WINDOW(整个窗口, 默认), -4=OBJID_CLIENT(客户区)
    outHandle — [输出] 根元素句柄
  返回值: 0=成功, <0=失败
  说明:   默认 OBJID_WINDOW 获取整个窗口（含标题栏、菜单栏、自绘控件等非客户区元素），
          兼容自绘窗口。用完后必须调用 MSaaRelease 释放。
```

```go
hwnd := findWindow("窗口标题")
var root uintptr
err := findimage.MSaaRootFromWindow(hwnd, 0, &root)   // 0 = 整个窗口
defer findimage.MSaaRelease(root)
```

---

### MSaaFindByPath — 按路径查找子元素

```
函数签名: int MSaaFindByPath(void* hwnd, int objId, const char* path, const char* sep, unsigned int* outHandle)
  参数:
    hwnd      — 目标窗口句柄 (Go: uintptr)
    objId     — 对象 ID: 0=OBJID_WINDOW(默认), -4=OBJID_CLIENT
    path      — 查找路径 (路径语法见上文)
    sep       — 路径分隔符，传 NULL 或 "" 使用默认 "/"
    outHandle — [输出] 匹配元素句柄
  返回值: 0=成功, MSAA_ERR_NOT_FOUND=路径未找到, <0=其他失败
  说明:   从窗口根开始逐层匹配子元素。找到后用 MSaaRelease 释放。
```

```go
// 查找名为「确定」的按钮
var h uintptr
err := findimage.MSaaFindByPath(hwnd, 0, []byte("确定"), nil, &h)
defer findimage.MSaaRelease(h)

// 按角色查找菜单项
err = findimage.MSaaFindByPath(hwnd, 0, []byte("role=menu bar/name=文件"), nil, &h)

// 自定义分隔符 ";"
err = findimage.MSaaFindByPath(hwnd, 0, []byte("#1;#2"), []byte(";"), &h)
```

---

### MSaaGetName — 获取元素名称

```
函数签名: int MSaaGetName(unsigned int handle, char* buf, int bufSize)
  参数:
    handle  — 元素句柄
    buf     — [输出] 名称字符串缓冲区 (UTF-8)
    bufSize — 缓冲区字节数 (需 >= 名称长度+1)
  返回值: 0=成功, MSAA_ERR_BUFFER=缓冲区太小
```

```go
name, err := findimage.MSaaGetString(h, "name") // 见下方 Go 封装说明
```

---

### MSaaGetValue — 获取元素的值

```
函数签名: int MSaaGetValue(unsigned int handle, char* buf, int bufSize)
  参数:
    handle  — 元素句柄
    buf     — [输出] 值字符串缓冲区 (UTF-8)
    bufSize — 缓冲区字节数
  返回值: 0=成功, MSAA_ERR_BUFFER=缓冲区太小
  说明:   适合读取文本框内容、滑块数值等。
```

---

### MSaaGetDefaultAction — 获取默认动作名

```
函数签名: int MSaaGetDefaultAction(unsigned int handle, char* buf, int bufSize)
  参数:
    handle  — 元素句柄
    buf     — [输出] 动作名字符串 (如 "Press", "Check", "Expand")
    bufSize — 缓冲区字节数
  返回值: 0=成功, MSAA_ERR_BUFFER=缓冲区太小
  说明:   返回空串表示该元素无默认操作。
```

---

### MSaaGetRole — 获取元素角色

```
函数签名: int MSaaGetRole(unsigned int handle, long* outRoleId, char* roleName, int roleNameSize)
  参数:
    handle       — 元素句柄
    outRoleId    — [输出] 角色 ID (ROLE_SYSTEM_* 常量)，可传 NULL
    roleName     — [输出] 角色文本 (如 "push button")，可传 NULL
    roleNameSize — roleName 缓冲区大小
  返回值: 0=成功, MSAA_ERR_BUFFER=缓冲区太小
```

```go
var roleId int32
roleName, err := findimage.MSaaGetRole(h, &roleId)
```

---

### MSaaGetLocation — 获取元素屏幕位置

```
函数签名: int MSaaGetLocation(unsigned int handle, long* x, long* y, long* w, long* h)
  参数:
    handle — 元素句柄
    x, y   — [输出] 元素左上角屏幕坐标 (像素)
    w, h   — [输出] 元素宽高 (像素)
  返回值: 0=成功, <0=失败
  说明:   坐标基于整个屏幕，可配合 input_ops 的 MouseMoveTo 直接点击。
```

```go
x, y, w, h, err := findimage.MSaaGetLocation(h)
// 点击元素中心
findimage.MouseMoveAndClick(int(x)+int(w)/2, int(y)+int(h)/2, 0)
```

---

### MSaaGetChildCount — 获取子元素数量

```
函数签名: int MSaaGetChildCount(unsigned int handle, long* outCount)
  参数:
    handle   — 元素句柄
    outCount — [输出] 子元素个数
  返回值: 0=成功, <0=失败
  说明:   对简单子元素 (VT_I4) 返回 0。
```

---

### MSaaGetChild — 获取第 index 个子元素

```
函数签名: int MSaaGetChild(unsigned int handle, int index, unsigned int* outHandle)
  参数:
    handle    — 父元素句柄
    index     — 子元素下标 (0-based)
    outHandle — [输出] 子元素句柄
  返回值: 0=成功, MSAA_ERR_NOT_FOUND=下标越界
  说明:   获取的子元素句柄用 MSaaRelease 释放。
```

```go
var count int32
findimage.MSaaGetChildCount(root, &count)
for i := 0; i < int(count); i++ {
    var child uintptr
    findimage.MSaaGetChild(root, i, &child)
    name, _ := findimage.MSaaGetName(child)
    fmt.Printf("[%d] %s\n", i, name)
    findimage.MSaaRelease(child)
}
```

---

### MSaaDoDefaultAction — 对元素执行默认操作

```
函数签名: int MSaaDoDefaultAction(unsigned int handle)
  参数:
    handle — 元素句柄
  返回值: 0=成功, MSAA_ERR_NO_ACTION=无默认操作
  说明:   执行元素的默认动作 (如点击按钮、勾选复选框、展开节点)。
```

```go
err := findimage.MSaaDoDefaultAction(h) // 点击按钮
```

---

### MSaaDoDefaultActionByPath — 按路径查找并执行默认操作

```
函数签名: int MSaaDoDefaultActionByPath(void* hwnd, int objId, const char* path, const char* sep)
  参数:
    hwnd   — 目标窗口句柄
    objId  — 对象 ID: 0=OBJID_WINDOW(默认), -4=OBJID_CLIENT
    path   — 查找路径
    sep    — 分隔符，NULL 用默认 "/"
  返回值: 0=成功, MSAA_ERR_NOT_FOUND=未找到, MSAA_ERR_NO_ACTION=无默认操作
  说明:   内部完成「查找 → 执行默认操作 → 释放」，一步到位，无需管理句柄。
```

```go
// 直接点击「确定」按钮
err := findimage.MSaaDoDefaultActionByPath(hwnd, 0, []byte("确定"), nil)

// 点击菜单栏的「文件」
err = findimage.MSaaDoDefaultActionByPath(hwnd, 0, []byte("role=menu bar/name=文件"), nil)
```

---

### MSaaRelease — 释放句柄

```
函数签名: void MSaaRelease(unsigned int handle)
  参数:
    handle — 元素句柄 (由 Find/GetChild 获得)
  返回值: 无
```

---

## 常用角色常量 (ROLE_SYSTEM_*)

`MSaaGetRole` 返回的 roleId 对应这些 Win32 常量：

| 角色 | ID | 角色 | ID |
|------|-----|------|-----|
| ROLE_SYSTEM_TITLEBAR | 1 | ROLE_SYSTEM_MENUBAR | 2 |
| ROLE_SYSTEM_SCROLLBAR | 3 | ROLE_SYSTEM_WINDOW | 9 |
| ROLE_SYSTEM_CLIENT | 10 | ROLE_SYSTEM_MENUPOPUP | 11 |
| ROLE_SYSTEM_MENUITEM | 12 | ROLE_SYSTEM_TOOLTIP | 13 |
| ROLE_SYSTEM_DIALOG | 18 | ROLE_SYSTEM_SEPARATOR | 21 |
| ROLE_SYSTEM_TOOLBAR | 22 | ROLE_SYSTEM_STATUSBAR | 23 |
| ROLE_SYSTEM_TABLE | 24 | ROLE_SYSTEM_COLUMNHEADER | 25 |
| ROLE_SYSTEM_CELL | 29 | ROLE_SYSTEM_LINK | 30 |
| ROLE_SYSTEM_LIST | 33 | ROLE_SYSTEM_LISTITEM | 34 |
| ROLE_SYSTEM_PAGETAB | 37 | ROLE_SYSTEM_STATICTEXT | 41 |
| ROLE_SYSTEM_TEXT | 42 | ROLE_SYSTEM_PUSHBUTTON | 43 |
| ROLE_SYSTEM_CHECKBUTTON | 44 | ROLE_SYSTEM_RADIOBUTTON | 45 |
| ROLE_SYSTEM_COMBOBOX | 46 | ROLE_SYSTEM_DROPLIST | 47 |
| ROLE_SYSTEM_PROGRESSBAR | 48 | ROLE_SYSTEM_SLIDER | 51 |
| ROLE_SYSTEM_SPINBUTTON | 52 | ROLE_SYSTEM_BUTTONDROPDOWN | 56 |
| ROLE_SYSTEM_BUTTONMENU | 57 | ROLE_SYSTEM_PAGETABLIST | 60 |
| ROLE_SYSTEM_CLOCK | 61 | ROLE_SYSTEM_SPLITBUTTON | 62 |

路径中 `role=` 匹配的文本是对应角色的英文名（如 `role=push button`、`role=menu item`），忽略大小写。

---

### MSaaFindByIndexPath — 按整数下标路径查找

```
函数签名: int MSaaFindByIndexPath(void* hwnd, int objId, const int* indices, int count, unsigned int* outHandle)
  参数:
    hwnd      — 目标窗口句柄 (Go: uintptr)
    objId     — 对象 ID: 0=OBJID_WINDOW(默认), -4=OBJID_CLIENT
    indices   — 整数下标数组 (Go: []int32)，1-based 第 N 个子元素
    count     — 数组长度
    outHandle — [输出] 匹配元素句柄
  返回值: 0=成功, MSAA_ERR_NOT_FOUND=路径未找到, <0=其他失败
  说明:   内部等价于路径 "#N1/#N2/#N3"，无需手工拼接字符串。
```

```go
// 相当于路径 "#4/#3/#2"
idx := []int32{4, 3, 2}
var h uintptr
err := findimage.MSaaFindByIndexPath(hwnd, 0, idx, &h)
defer findimage.MSaaRelease(h)
```

---

### MSaaDoDefaultActionByIndexPath — 按整数下标路径执行默认操作

```
函数签名: int MSaaDoDefaultActionByIndexPath(void* hwnd, int objId, const int* indices, int count)
  参数:
    hwnd    — 目标窗口句柄
    objId   — 对象 ID: 0=OBJID_WINDOW(默认), -4=OBJID_CLIENT
    indices — 整数下标数组 (1-based)
    count   — 数组长度
  返回值: 0=成功, MSAA_ERR_NOT_FOUND=未找到, MSAA_ERR_NO_ACTION=无默认操作
  说明:   一步完成「按下标查找 → 执行默认操作 → 释放」，无需管理句柄。
```

---

## 完整 Go 示例

```go
package main

import (
    "fmt"
    "os"
    "syscall"
    "unsafe"
)

func main() {
    hwnd := findWindow("计算器")

    // 1. 遍历一级子元素，打印名称与角色
    var root uintptr
    if findimage.MSaaRootFromWindow(hwnd, 0, &root) != 0 {
        fmt.Println("获取根失败:", findimage.MSaaGetLastError())
        return
    }
    defer findimage.MSaaRelease(root)

    var count int32
    findimage.MSaaGetChildCount(root, &count)
    for i := 0; i < int(count); i++ {
        var child uintptr
        if findimage.MSaaGetChild(root, i, &child) != 0 {
            continue
        }
        name, _ := findimage.MSaaGetName(child)
        roleName, _ := findimage.MSaaGetRole(child, nil)
        fmt.Printf("[%d] %s (%s)\n", i, name, roleName)
        findimage.MSaaRelease(child)
    }

    // 2. 直接点击「1」按钮
    err := findimage.MSaaDoDefaultActionByPath(hwnd, 0, []byte("1"), nil)
    if err != 0 {
        fmt.Printf("点击失败: %s\n", findimage.MSaaGetLastError())
        return
    }

    // 3. 查找元素后读取位置，再用鼠标点击中心
    var btn uintptr
    if findimage.MSaaFindByPath(hwnd, 0, []byte("="), nil, &btn) == 0 {
        defer findimage.MSaaRelease(btn)
        x, y, w, h, _ := findimage.MSaaGetLocation(btn)
        findimage.MouseMoveAndClick(int(x)+int(w)/2, int(y)+int(h)/2, 0)
    }

    fmt.Println("完成")
}

func findWindow(title string) uintptr {
    user32 := syscall.NewLazyDLL("user32.dll")
    p := user32.NewProc("FindWindowW")
    t, _ := syscall.UTF16PtrFromString(title)
    hwnd, _, _ := p.Call(0, uintptr(unsafe.Pointer(t)))
    return hwnd
}
```

---

## 注意事项

1. **MSAA 适用对象**: 主要针对传统 Win32 控件（标准按钮、菜单、列表等）。WPF/UWP/Electron 等现代 UI 推荐改用 UI Automation (UIA)，MSAA 只能识别到有限层级，`MSaaGetChildCount` 往往返回 0。
2. **跨进程**: 访问其他进程窗口时，MSAA 会通过目标进程的 MSAA 辅助进程通信，目标程序需保持运行。
3. **句柄泄漏**: 通过 `MSaaFindByPath` / `MSaaGetChild` / `MSaaRootFromWindow` 获取的句柄必须 `MSaaRelease`；`MSaaDoDefaultActionByPath` 内部已自动释放，无需额外处理。
4. **线程安全**: GIT marshaling 使句柄可跨线程使用；`MSaaGetLastError` 的返回字符串受 mutex 保护。
5. **管理员权限**: 访问高权限进程（管理员运行）时，调用方也需管理员权限，否则 `AccessibleObjectFromWindow` 可能返回失败。
6. **文本编码**: 所有字符串输出均为 UTF-8，支持中文。

---

## 更新日志

### v1.0.0 (2026-07-28)

- 初始版本
- 15 个导出函数：初始化/清理/错误、查找、属性读取、子元素枚举、默认操作
- 支持按名称/角色/下标的路径查找语法
- GIT 跨线程 marshaling，句柄可安全跨线程使用