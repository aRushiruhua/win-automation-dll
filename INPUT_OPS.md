# 鼠标/键盘 驱动级模拟操作 (input_ops)

基于 Windows `SendInput` API 的驱动级鼠标键盘模拟模块，从同一个 `opencv_findimage.dll` 导出。

## 技术方案

`SendInput` 是 Windows 用户态最底层的输入模拟 API，直接将 `INPUT` 结构体注入系统输入队列，效果等同于物理设备输入。绝大多数游戏/应用自动化工具都基于此实现。

- **鼠标**: 支持绝对/相对移动、点击、双击、按下/释放、拖拽、滚轮
- **键盘**: 支持虚拟键码、扫描码、Unicode 文本、组合键
- **窗口感知**: 客户区坐标自动转屏幕坐标（`ClientToScreen`）、支持窗口切换后发送按键
- **线程安全**: 错误信息 mutex 保护

## 编译

`input_ops.cpp` 已加入 `CMakeLists.txt` 的 `SOURCES`，无需手动配置。
编译时自动定义 `INPUT_OPS_EXPORTS` 宏以启用 `__declspec(dllexport)`。

依赖: 仅 `user32.lib`（CMakeLists.txt 已隐含链接），不依赖 OpenCV。

---

## 通用约定

**返回值**: 所有函数返回 `int`：
- `0` — 成功
- `<0` — 失败（调用 `InputGetLastError()` 获取详细错误）

**错误码常量**:

| 常量 | 值 | 含义 |
|------|-----|------|
| `INPUT_OK` | 0 | 成功 |
| `INPUT_ERR_PARAM` | -1 | 参数错误（空指针、非法值等） |
| `INPUT_ERR_SEND_INPUT` | -2 | `SendInput` API 调用失败 |

**坐标体系**:
- 屏幕坐标 `(x, y)` — 相对于整个虚拟桌面左上角，单位像素
- 客户区坐标 `(clientX, clientY)` — 相对于窗口客户区左上角，不含标题栏和边框
- 鼠标绝对坐标 `(0~65535, 0~65535)` — `SendInput` 内部使用，`MouseMoveTo` 已自动换算

**窗口句柄 `hwnd`**: `void*` 类型，即 Go 中的 `uintptr`（Win32 `HWND`）

**键码**:
- 虚拟键码 `vkCode` — Windows `VK_*` 系列常量，如 `VK_RETURN=13`, `'A'=65`
- 扫描码 `scancode` — 硬件层面键码，不经过键盘布局翻译

---

## 错误信息

### InputGetLastError — 获取最后一次错误描述

```
函数签名: const char* InputGetLastError(void)
  参数:   无
  返回值: const char* — 静态字符串指针，线程安全
  说明:   获取最近一次 input_ops 函数失败的错误详情
```

```go
errMsg := findimage.InputGetLastError()
```

---

## 一、鼠标 — 屏幕全局坐标

### MouseMoveTo — 移动鼠标到绝对坐标

```
函数签名: int MouseMoveTo(int x, int y)
  参数:
    x  — 目标屏幕 X 坐标 (像素，0 为桌面最左)
    y  — 目标屏幕 Y 坐标 (像素，0 为桌面最上)
  返回值: 0=成功, <0=失败
  说明:   已自动处理 DPI 缩放和多显示器环境
```

```go
// 移动到屏幕绝对坐标 (1920, 1080)
err := findimage.MouseMoveTo(1920, 1080)
```

### MouseMoveRel — 鼠标相对移动

```
函数签名: int MouseMoveRel(int dx, int dy)
  参数:
    dx — 水平偏移量 (像素，正=右，负=左)
    dy — 垂直偏移量 (像素，正=下，负=上)
  返回值: 0=成功, <0=失败
```

```go
// 相对当前位置向右 100 像素，向下 50 像素
err := findimage.MouseMoveRel(100, 50)
```

### MouseClickLeft — 左键单击

```
函数签名: int MouseClickLeft(void)
  参数:   无
  返回值: 0=成功, <0=失败
  说明:   在当前鼠标位置按下并释放左键
```

```go
err := findimage.MouseClickLeft()
```

### MouseClickRight — 右键单击

```
函数签名: int MouseClickRight(void)
  参数:   无
  返回值: 0=成功, <0=失败
  说明:   在当前鼠标位置按下并释放右键
```

```go
err := findimage.MouseClickRight()
```

### MouseClickMiddle — 中键单击

```
函数签名: int MouseClickMiddle(void)
  参数:   无
  返回值: 0=成功, <0=失败
  说明:   在当前鼠标位置按下并释放中键（滚轮按下）
```

```go
err := findimage.MouseClickMiddle()
```

### MouseDoubleClickLeft — 左键双击

```
函数签名: int MouseDoubleClickLeft(void)
  参数:   无
  返回值: 0=成功, <0=失败
  说明:   在当前鼠标位置执行左键双击（按下→释放→按下→释放）
```

```go
err := findimage.MouseDoubleClickLeft()
```

### MouseDown — 鼠标按下

```
函数签名: int MouseDown(int button)
  参数:
    button — 按键编号:
      0 = 左键
      1 = 右键
      2 = 中键
      3 = 侧键 X1（浏览器前进键）
      4 = 侧键 X2（浏览器后退键）
  返回值: 0=成功, <0=失败
  说明:   只按下不释放，需配合 MouseUp 使用
```

```go
findimage.MouseDown(0)  // 按住左键
findimage.MouseDown(3)  // 按住侧键X1
```

### MouseUp — 鼠标释放

```
函数签名: int MouseUp(int button)
  参数:
    button — 按键编号（同 MouseDown）:
      0 = 左键, 1 = 右键, 2 = 中键, 3 = X1, 4 = X2
  返回值: 0=成功, <0=失败
  说明:   释放之前 MouseDown 按住的键
```

```go
findimage.MouseUp(0)    // 释放左键
```

### MouseScroll — 垂直滚轮

```
函数签名: int MouseScroll(int amount)
  参数:
    amount — 滚动量，以 WHEEL_DELTA(120) 为单位:
      正数  = 向上滚动 (120 = 向上滚一行/刻度)
      负数  = 向下滚动 (-120 = 向下滚一行/刻度)
      ±240 = 滚动两行/刻度，依此类推
  返回值: 0=成功, <0=失败
```

```go
findimage.MouseScroll(120)   // 向上滚动一行
findimage.MouseScroll(-120)  // 向下滚动一行
findimage.MouseScroll(-720)  // 向下快速滚动 6 行
```

### MouseScrollHorizontal — 水平滚轮

```
函数签名: int MouseScrollHorizontal(int amount)
  参数:
    amount — 水平滚动量 (同上规则):
      正数  = 向右滚动
      负数  = 向左滚动
  返回值: 0=成功, <0=失败
  说明:   仅支持有水平滚轮硬件的鼠标
```

```go
findimage.MouseScrollHorizontal(120)   // 向右滚动
findimage.MouseScrollHorizontal(-120)  // 向左滚动
```

### MouseMoveAndClick — 移动并点击

```
函数签名: int MouseMoveAndClick(int x, int y, int button)
  参数:
    x, y   — 目标屏幕坐标 (像素)
    button — 按键编号: 0=左键, 1=右键, 2=中键
  返回值: 0=成功, <0=失败
  说明:   将鼠标移到 (x,y) 后按下并释放指定键，一步完成
```

```go
findimage.MouseMoveAndClick(100, 200, 0)  // 移到 (100,200) 左键单击
findimage.MouseMoveAndClick(100, 200, 1)  // 移到 (100,200) 右键单击
```

### MouseDrag — 拖拽

```
函数签名: int MouseDrag(int x1, int y1, int x2, int y2, int steps)
  参数:
    x1, y1 — 拖拽起点屏幕坐标
    x2, y2 — 拖拽终点屏幕坐标
    steps  — 中间分段步数:
      0   = 不分段，直接跳到终点
      10~50 = 将路径分成 steps+1 段平滑移动（推荐值）
  返回值: 0=成功, <0=失败
  说明:   在起点按下左键，经过中间点平滑移动，在终点释放
```

```go
// 从 (100,100) 拖到 (500,300)，分 10 段平滑移动
findimage.MouseDrag(100, 100, 500, 300, 10)
```

### GetMousePos — 获取鼠标当前位置

```
函数签名: int GetMousePos(int* outX, int* outY)
  参数:
    outX — [输出] 当前鼠标屏幕 X 坐标
    outY — [输出] 当前鼠标屏幕 Y 坐标
  返回值: 0=成功, <0=失败
```

```go
x, y, err := findimage.GetMousePos()
if err != nil {
    // 处理错误
}
fmt.Printf("鼠标位置: (%d, %d)\n", x, y)
```

---

## 二、鼠标 — 窗口客户区坐标

**通用说明**: 所有 `*InWindow` 函数内部自动调用 `ClientToScreen` 将客户区坐标转为屏幕坐标，
然后执行对应的全局坐标操作。窗口最小化时自动 `ShowWindow(SW_RESTORE)` 恢复。

### GetWindowClientOrigin — 获取窗口客户区左上角屏幕坐标

```
函数签名: int GetWindowClientOrigin(void* hwnd, int* outX, int* outY)
  参数:
    hwnd  — 目标窗口句柄 (Go: uintptr)
    outX  — [输出] 客户区左上角屏幕 X 坐标
    outY  — [输出] 客户区左上角屏幕 Y 坐标
  返回值: 0=成功, <0=失败
  说明:   用于手动换算: screenX = originX + clientX
```

```go
originX, originY, err := findimage.GetWindowClientOrigin(hwnd)
// screenX = originX + clientX, screenY = originY + clientY
```

### MouseMoveInWindow — 移动鼠标到窗口客户区坐标

```
函数签名: int MouseMoveInWindow(void* hwnd, int clientX, int clientY)
  参数:
    hwnd    — 目标窗口句柄 (Go: uintptr)
    clientX — 窗口客户区 X 坐标 (像素)
    clientY — 窗口客户区 Y 坐标 (像素)
  返回值: 0=成功, <0=失败
```

```go
// 把鼠标移到窗口客户区坐标 (200, 150) 处
err := findimage.MouseMoveInWindow(hwnd, 200, 150)
```

### LeftClickInWindow — 窗口客户区左键单击

```
函数签名: int LeftClickInWindow(void* hwnd, int clientX, int clientY)
  参数:
    hwnd    — 目标窗口句柄
    clientX — 点击点 X (窗口客户区坐标)
    clientY — 点击点 Y (窗口客户区坐标)
  返回值: 0=成功, <0=失败
  说明:   移动鼠标到客户区坐标并执行左键单击
```

```go
err := findimage.LeftClickInWindow(hwnd, 300, 200)
```

### RightClickInWindow — 窗口客户区右键单击

```
函数签名: int RightClickInWindow(void* hwnd, int clientX, int clientY)
  参数:
    hwnd    — 目标窗口句柄
    clientX — 点击点 X (窗口客户区坐标)
    clientY — 点击点 Y (窗口客户区坐标)
  返回值: 0=成功, <0=失败
```

```go
err := findimage.RightClickInWindow(hwnd, 300, 200)
```

### MiddleClickInWindow — 窗口客户区中键单击

```
函数签名: int MiddleClickInWindow(void* hwnd, int clientX, int clientY)
  参数:
    hwnd    — 目标窗口句柄
    clientX — 点击点 X (窗口客户区坐标)
    clientY — 点击点 Y (窗口客户区坐标)
  返回值: 0=成功, <0=失败
```

```go
err := findimage.MiddleClickInWindow(hwnd, 300, 200)
```

### DoubleClickInWindow — 窗口客户区左键双击

```
函数签名: int DoubleClickInWindow(void* hwnd, int clientX, int clientY)
  参数:
    hwnd    — 目标窗口句柄
    clientX — 点击点 X (窗口客户区坐标)
    clientY — 点击点 Y (窗口客户区坐标)
  返回值: 0=成功, <0=失败
  说明:   移动鼠标到客户区坐标并执行左键双击
```

```go
err := findimage.DoubleClickInWindow(hwnd, 300, 200)
```

### ClickInWindow — 窗口客户区通用点击

```
函数签名: int ClickInWindow(void* hwnd, int clientX, int clientY, int button)
  参数:
    hwnd    — 目标窗口句柄
    clientX — 点击点 X (窗口客户区坐标)
    clientY — 点击点 Y (窗口客户区坐标)
    button  — 按键: 0=左键, 1=右键, 2=中键
  返回值: 0=成功, <0=失败
```

```go
err := findimage.ClickInWindow(hwnd, 300, 200, 0)  // 左键
err  = findimage.ClickInWindow(hwnd, 300, 200, 1)  // 右键
```

### MouseScrollInWindow — 窗口客户区滚轮

```
函数签名: int MouseScrollInWindow(void* hwnd, int clientX, int clientY, int amount)
  参数:
    hwnd    — 目标窗口句柄
    clientX — 鼠标位置 X (窗口客户区坐标)
    clientY — 鼠标位置 Y (窗口客户区坐标)
    amount  — 滚动量: 正=上, 负=下, 单位 120 (同 MouseScroll)
  返回值: 0=成功, <0=失败
  说明:   先移动鼠标到客户区坐标，再执行滚轮
```

```go
err := findimage.MouseScrollInWindow(hwnd, 200, 150, 120)   // 向上滚
err  = findimage.MouseScrollInWindow(hwnd, 200, 150, -360)  // 向下快速滚 3 行
```

### MouseDragInWindow — 窗口客户区拖拽

```
函数签名: int MouseDragInWindow(void* hwnd, int x1, int y1, int x2, int y2, int steps)
  参数:
    hwnd   — 目标窗口句柄
    x1, y1 — 拖拽起点 (窗口客户区坐标)
    x2, y2 — 拖拽终点 (窗口客户区坐标)
    steps  — 中间分段步数: 0=不分段, 10~50=平滑拖拽
  返回值: 0=成功, <0=失败
```

```go
// 从客户区 (100,100) 拖到 (400,300)，20 段平滑
err := findimage.MouseDragInWindow(hwnd, 100, 100, 400, 300, 20)
```

### GetMousePosInWindow — 获取鼠标在窗口内的相对位置

```
函数签名: int GetMousePosInWindow(void* hwnd, int* outClientX, int* outClientY)
  参数:
    hwnd       — 目标窗口句柄
    outClientX — [输出] 鼠标在窗口客户区内的 X 坐标
    outClientY — [输出] 鼠标在窗口客户区内的 Y 坐标
  返回值: 0=成功, <0=失败
  说明:   通过 ScreenToClient 将屏幕坐标转为客户区坐标。
          如果鼠标不在窗口内，返回值可能是负数或超出窗口范围。
```

```go
cx, cy, err := findimage.GetMousePosInWindow(hwnd)
fmt.Printf("鼠标在窗口内位置: (%d, %d)\n", cx, cy)
```

---

## 三、键盘 — 通用操作

### 虚拟键码速查表

| 按键 | vkCode | 按键 | vkCode | 按键 | vkCode |
|------|--------|------|--------|------|--------|
| VK_RETURN (回车) | 13 | VK_ESCAPE | 27 | VK_SPACE | 32 |
| VK_TAB | 9 | VK_BACK | 8 | VK_DELETE | 46 |
| VK_INSERT | 45 | VK_HOME | 36 | VK_END | 35 |
| VK_PRIOR (PgUp) | 33 | VK_NEXT (PgDn) | 34 | VK_SNAPSHOT | 44 |
| 'A' ~ 'Z' | 65~90 | '0'~'9' | 48~57 | VK_NUMPAD0~9 | 96~105 |
| F1~F12 | 112~123 | VK_LEFT | 37 | VK_UP | 38 |
| VK_RIGHT | 39 | VK_DOWN | 40 | VK_APPS | 93 |
| VK_SHIFT | 16 | VK_CONTROL | 17 | VK_MENU(Alt) | 18 |
| VK_LWIN | 91 | VK_RWIN | 92 | VK_CAPITAL | 20 |
| VK_NUMLOCK | 144 | VK_SCROLL | 145 | VK_PAUSE | 19 |
| VK_OEM_PLUS(=) | 187 | VK_OEM_MINUS(-) | 189 | VK_OEM_COMMA(,) | 188 |
| VK_OEM_PERIOD(.) | 190 | VK_OEM_1(;) | 186 | VK_OEM_2(/) | 191 |
| VK_OEM_3(`) | 192 | VK_OEM_4([) | 219 | VK_OEM_5(\\) | 220 |
| VK_OEM_6(]) | 221 | VK_OEM_7(') | 222 |  |  |

### KeyDown — 按下按键

```
函数签名: int KeyDown(int vkCode)
  参数:
    vkCode — Windows 虚拟键码 (VK_* 系列常量)
  返回值: 0=成功, <0=失败
  说明:   只按下不释放，需配合 KeyUp 使用。
          扩展键 (方向键、Insert、Delete 等) 自动设 KEYEVENTF_EXTENDEDKEY。
```

```go
findimage.KeyDown(65)   // 按下 'A'
findimage.KeyDown(13)   // 按下回车
findimage.KeyDown(37)   // 按下左方向键
```

### KeyUp — 释放按键

```
函数签名: int KeyUp(int vkCode)
  参数:
    vkCode — Windows 虚拟键码
  返回值: 0=成功, <0=失败
  说明:   释放之前 KeyDown 按住的键
```

```go
findimage.KeyUp(65)     // 释放 'A'
findimage.KeyUp(13)     // 释放回车
```

### KeyTap — 敲击按键 (按下+释放)

```
函数签名: int KeyTap(int vkCode)
  参数:
    vkCode — Windows 虚拟键码
  返回值: 0=成功, <0=失败
  说明:   按下后延迟 1ms 再释放，确保底层驱动正确处理
```

```go
findimage.KeyTap(13)    // 敲击回车
findimage.KeyTap(27)    // 敲击 ESC
findimage.KeyTap('C')   // 敲击 'C' 键 (字符字面量会自动转为 vkCode)
```

### KeyCombo — 组合键

```
函数签名: int KeyCombo(int mods, int vkCode)
  参数:
    mods   — 修饰键掩码，可按位或组合:
      1 = Ctrl  (VK_CONTROL)
      2 = Alt   (VK_MENU)
      4 = Shift (VK_SHIFT)
      8 = Win   (VK_LWIN)
    vkCode — 目标键虚拟键码
  返回值: 0=成功, <0=失败
  说明:   先依次按下修饰键 → 按下目标键 → 释放目标键 → 逆序释放修饰键
```

```go
findimage.KeyCombo(1, 67)     // Ctrl+C      (mods=1, vkCode='C'=67)
findimage.KeyCombo(1, 86)     // Ctrl+V      (mods=1, vkCode='V'=86)
findimage.KeyCombo(1|2, 46)   // Ctrl+Alt+Del (mods=3=1+2, vkCode=VK_DELETE=46)
findimage.KeyCombo(5, 9)      // Ctrl+Shift+Tab (mods=5=1+4, vkCode=VK_TAB=9)
findimage.KeyCombo(8, 68)     // Win+D       (mods=8, vkCode='D'=68)
```

### KeyModDown — 单独按下修饰键

```
函数签名: int KeyModDown(int mod)
  参数:
    mod — 修饰键: 1=Ctrl, 2=Alt, 4=Shift, 8=Win
  返回值: 0=成功, <0=失败
  说明:   单独按下修饰键不放，适合配合其他操作模拟三键组合
```

```go
findimage.KeyModDown(1)  // 按住 Ctrl
// ... 执行其他操作 ...
findimage.KeyModUp(1)    // 释放 Ctrl
```

### KeyModUp — 单独释放修饰键

```
函数签名: int KeyModUp(int mod)
  参数:
    mod — 修饰键: 1=Ctrl, 2=Alt, 4=Shift, 8=Win
  返回值: 0=成功, <0=失败
```

```go
findimage.KeyModUp(2)    // 释放 Alt
```

### KeyTypeText — 输入 Unicode 文本 (支持中文)

```
函数签名: int KeyTypeText(const char* text, int textLen)
  参数:
    text    — UTF-8 编码的字符串 (C 风格，Go 中自动处理)
    textLen — 字符串长度 (字节数):
      -1  = 自动以 strlen(text) 计算 (\0 结尾)
      >=0 = 取前 textLen 个字节
  返回值: 0=成功, <0=失败
  说明:   通过 KEYEVENTF_UNICODE 逐个字符发送，支持中文、日文等任何 Unicode 字符。
          内部自动 UTF-8 → UTF-16 转换。
```

```go
findimage.KeyTypeText("你好世界", -1)   // 输入中文 (自动取长度)
findimage.KeyTypeText("hello", 5)      // 输入英文 (指定前5字节)
findimage.KeyTypeText("你好", -1)         // 输入 "你好"
```

### KeyTapByScanCode — 扫描码按键 (绕过键盘布局)

```
函数签名: int KeyTapByScanCode(int scancode, int extended)
  参数:
    scancode — 硬件扫描码 (Set 1)
    extended — 是否扩展键:
      0 = 普通键
      1 = 扩展键 (如方向键、Insert、Delete 等)
  返回值: 0=成功, <0=失败
  说明:   直接使用硬件扫描码发送按键，不经过键盘布局翻译。
          适合国际化键盘或游戏场景（某些游戏只认扫描码）。
```

```go
findimage.KeyTapByScanCode(0x1E, 0)    // 扫描码 0x1E (A键), 普通键
findimage.KeyTapByScanCode(0x48, 1)    // 扫描码 0x48 (上箭头), 扩展键
findimage.KeyTapByScanCode(0x1C, 0)    // 扫描码 0x1C (回车)
```

### KeyTapMulti — 连续多次按键

```
函数签名: int KeyTapMulti(int vkCode, int count, int intervalMs)
  参数:
    vkCode     — Windows 虚拟键码
    count      — 重复次数 (必须 >0)
    intervalMs — 每次按键间隔 (毫秒), 0 = 无间隔
  返回值: 0=成功, <0=失败
  说明:   按同一个键 count 次，每次间隔 intervalMs 毫秒
```

```go
// 按 5 次 Tab 键，每次间隔 100ms
findimage.KeyTapMulti(9, 5, 100)

// 快速按 3 次空格
findimage.KeyTapMulti(32, 3, 50)
```

---

## 四、键盘 — 窗口定向操作

**通用说明**: 这三个函数会先 `SetForegroundWindow` 将窗口切到前台，等待 50ms 让系统完成切换，然后再发送按键。
适合游戏窗口场景（游戏通常只响应前台窗口的输入）。

### KeyTapToWindow — 切换到窗口并按键

```
函数签名: int KeyTapToWindow(void* hwnd, int vkCode)
  参数:
    hwnd   — 目标窗口句柄
    vkCode — Windows 虚拟键码
  返回值: 0=成功, <0=失败
  说明:   恢复最小化窗口 → SetForegroundWindow → Sleep(50ms) → KeyTap
```

```go
findimage.KeyTapToWindow(hwnd, 112)  // 切换到窗口，按 F1
findimage.KeyTapToWindow(hwnd, 27)   // 切换到窗口，按 ESC
```

### KeyComboToWindow — 切换到窗口并发送组合键

```
函数签名: int KeyComboToWindow(void* hwnd, int mods, int vkCode)
  参数:
    hwnd   — 目标窗口句柄
    mods   — 修饰键掩码: 1=Ctrl, 2=Alt, 4=Shift, 8=Win
    vkCode — 目标键虚拟键码
  返回值: 0=成功, <0=失败
```

```go
findimage.KeyComboToWindow(hwnd, 1, 86)   // 切换到窗口，Ctrl+V (粘贴)
findimage.KeyComboToWindow(hwnd, 1, 67)   // 切换到窗口，Ctrl+C (复制)
```

### KeyTypeTextToWindow — 切换到窗口并输入文本

```
函数签名: int KeyTypeTextToWindow(void* hwnd, const char* text, int textLen)
  参数:
    hwnd    — 目标窗口句柄
    text    — UTF-8 字符串
    textLen — 长度: -1=自动, >=0=指定字节数
  返回值: 0=成功, <0=失败
```

```go
findimage.KeyTypeTextToWindow(hwnd, "你好世界", -1)
findimage.KeyTypeTextToWindow(hwnd, "/tp 100 64 200", -1)  // 输入游戏指令
```

---

## 五、状态查询

### IsKeyDown — 查询键是否按下

```
函数签名: int IsKeyDown(int vkCode)
  参数:
    vkCode — Windows 虚拟键码
  返回值:
    1  = 当前按下
    0  = 当前未按下
    <0 = 错误
  说明:   基于 GetAsyncKeyState，实时反映物理键盘状态
```

```go
pressed := findimage.IsKeyDown(65)   // 'A' 是否按下?  1=是 0=否
pressed  = findimage.IsKeyDown(16)   // Shift 是否按下?
```

### IsMouseButtonDown — 查询鼠标按键是否按下

```
函数签名: int IsMouseButtonDown(int button)
  参数:
    button — 按键编号: 0=左键, 1=右键, 2=中键
  返回值:
    1  = 当前按下
    0  = 当前未按下
    <0 = 参数错误
```

```go
pressed := findimage.IsMouseButtonDown(0)   // 左键是否按下?
pressed  = findimage.IsMouseButtonDown(1)   // 右键是否按下?
```

---

## 完整示例

```go
package main

import (
    "fmt"
    "os"
    "syscall"
    "unsafe"

    "findimage"
)

func main() {
    // 1. 找到目标窗口
    hwnd := findWindow("游戏窗口标题")

    // 2. 初始化截图模块
    if !findimage.WgcIsSupported() {
        fmt.Println("系统不支持 WGC")
        return
    }
    findimage.WgcInit()
    defer findimage.WgcShutdown()

    // 3. 截图 → 找图 → 获得按钮在窗口内的坐标
    pngBytes, _ := findimage.WgcCaptureWindowToPNG(hwnd, 0)
    tplBytes, _ := os.ReadFile("button.png")
    result, err := findimage.FindImageFromBytes(pngBytes, tplBytes, 0.9, 0)
    if err != nil {
        fmt.Println("未找到按钮")
        return
    }

    // 4. 在窗口客户区坐标处左键点击按钮
    err = findimage.LeftClickInWindow(hwnd, result.X, result.Y)
    if err != nil {
        fmt.Printf("点击失败: %s\n", findimage.InputGetLastError())
        return
    }

    // 5. 等待响应后，切换到窗口发技能键
    findimage.KeyTapToWindow(hwnd, 112) // F1 技能

    // 6. 输入聊天消息
    findimage.KeyTapToWindow(hwnd, 13)                    // 回车打开聊天
    findimage.KeyTypeTextToWindow(hwnd, "你好！", -1)       // 输入中文
    findimage.KeyTapToWindow(hwnd, 13)                    // 回车发送

    // 7. 拖拽物品
    findimage.MouseDragInWindow(hwnd, 100, 100, 300, 300, 20)

    // 8. 查询当前鼠标位置
    mx, my, _ := findimage.GetMousePos()
    fmt.Printf("当前鼠标屏幕坐标: (%d, %d)\n", mx, my)

    fmt.Println("操作完成")
}

func findWindow(title string) uintptr {
    user32 := syscall.NewLazyDLL("user32.dll")
    findWindowW := user32.NewProc("FindWindowW")
    titlePtr, _ := syscall.UTF16PtrFromString(title)
    hwnd, _, _ := findWindowW.Call(0, uintptr(unsafe.Pointer(titlePtr)))
    return hwnd
}
```

---

## 注意事项

1. **管理员权限**: `SendInput` 到高权限进程（如管理员运行的游戏）时，调用方也必须以管理员权限运行
2. **UIPI (用户界面特权隔离)**: Vista+ 低权限进程无法向高权限进程发送输入
3. **前台窗口**: 某些游戏只响应前台窗口的输入，窗口客户区操作不强制切前台；如需切前台用 `*ToWindow` 系列函数
4. **DPI 缩放**: `MouseMoveTo` 等绝对坐标函数已通过 `GetDeviceCaps` 自动处理 DPI 缩放
5. **多显示器**: 绝对坐标基于整个虚拟桌面，坐标可能跨越多个显示器
6. **SendInput 不是内核驱动**: `SendInput` 工作在用户态最低层，对绝大多数应用有效。如果游戏使用了内核级反作弊（如 Vanguard、Faceit AC），可能拦截 SendInput，此时需要真正的内核驱动方案

---

## 更新日志

### v1.0.0 (2026-07-28)

- 初始版本
- 鼠标: 12 个全局坐标函数 + 10 个窗口客户区函数
- 键盘: 10 个通用函数 + 3 个窗口定向函数
- 状态查询: 4 个函数
- 支持拖拽、滚轮、扫描码、Unicode 文本、连续多次按键
