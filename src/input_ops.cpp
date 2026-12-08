// ================================================================
//  input_ops.cpp — 驱动级 鼠标/键盘 模拟操作
//  基于 Windows SendInput API，工作在用户态最低层。
//  编译要求: Windows Vista+, C++17
//  依赖: user32.lib
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <string>
#include <vector>
#include <cmath>

#pragma comment(lib, "user32.lib")

// ================================================================
//  导出宏
// ================================================================
#ifdef INPUT_OPS_EXPORTS
#define INPUT_API __declspec(dllexport)
#else
#define INPUT_API __declspec(dllimport)
#endif

// ================================================================
//  错误码
// ================================================================
#define INPUT_OK                    0
#define INPUT_ERR_PARAM            -1
#define INPUT_ERR_SEND_INPUT       -2
#define INPUT_ERR_NOT_INITIALIZED  -3

// ================================================================
//  错误信息存储 (v2.0.0: thread_local — 并发调用错误互不覆盖;
//  键鼠操作本身基于 SendInput/GetAsyncKeyState 等 OS API, 天然线程安全)
// ================================================================
static thread_local std::string g_inputLastError;

static void SetInputError(const std::string& msg) {
    g_inputLastError = msg;
}

static int InputError(int code, const std::string& msg) {
    SetInputError(msg);
    return code;
}

// ================================================================
//  内部: 发送 INPUT 数组
// ================================================================
static int SendInputArray(INPUT* inputs, int count) {
    UINT sent = SendInput((UINT)count, inputs, sizeof(INPUT));
    if (sent != (UINT)count) {
        return InputError(INPUT_ERR_SEND_INPUT,
            "SendInput failed: sent " + std::to_string(sent) +
            " of " + std::to_string(count));
    }
    return INPUT_OK;
}

// ================================================================
//  内部: 获取当前显示器 DPI 缩放
// ================================================================
static void GetScreenScale(double& scaleX, double& scaleY) {
    HDC hdc = GetDC(NULL);
    scaleX = (double)GetDeviceCaps(hdc, DESKTOPHORZRES) / (double)GetSystemMetrics(SM_CXSCREEN);
    scaleY = (double)GetDeviceCaps(hdc, DESKTOPVERTRES) / (double)GetSystemMetrics(SM_CYSCREEN);
    ReleaseDC(NULL, hdc);
}

// ================================================================
//  内部: 构建绝对坐标的 MOUSEINPUT (0~65535 范围)
// ================================================================
static MOUSEINPUT MakeAbsoluteMouse(int screenX, int screenY) {
    double scaleX = 1.0, scaleY = 1.0;
    GetScreenScale(scaleX, scaleY);

    int absX = (int)((double)screenX * 65535.0 / ((double)GetSystemMetrics(SM_CXSCREEN) * scaleX) + 0.5);
    int absY = (int)((double)screenY * 65535.0 / ((double)GetSystemMetrics(SM_CYSCREEN) * scaleY) + 0.5);

    if (absX < 0) absX = 0;
    if (absX > 65535) absX = 65535;
    if (absY < 0) absY = 0;
    if (absY > 65535) absY = 65535;

    MOUSEINPUT mi = {};
    mi.dx = absX;
    mi.dy = absY;
    mi.dwFlags = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE;
    mi.mouseData = 0;
    mi.time = 0;
    mi.dwExtraInfo = 0;
    return mi;
}

// ================================================================
//  API 0 — 获取错误信息
// ================================================================

extern "C" INPUT_API const char* InputGetLastError(void) {
    return g_inputLastError.c_str();
}

// ================================================================
//  API 1 — 鼠标移动到绝对坐标 (屏幕坐标)
// ================================================================

/*
 * MouseMoveTo
 *   将鼠标移动到屏幕绝对坐标 (x, y)，像素单位。
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int MouseMoveTo(int x, int y) {

    SetInputError("");

    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi = MakeAbsoluteMouse(x, y);

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 2 — 鼠标相对移动
// ================================================================

/*
 * MouseMoveRel
 *   鼠标相对当前位置移动 (dx, dy) 像素。
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int MouseMoveRel(int dx, int dy) {

    SetInputError("");

    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi.dx = dx;
    input.mi.dy = dy;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    input.mi.mouseData = 0;
    input.mi.time = 0;
    input.mi.dwExtraInfo = 0;

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 3 — 鼠标左键单击
// ================================================================

/*
 * MouseClickLeft
 *   在当前鼠标位置执行左键单击（按下 + 释放）。
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int MouseClickLeft(void) {
    SetInputError("");

    INPUT inputs[2] = {};

    // 按下
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;

    // 释放
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;

    return SendInputArray(inputs, 2);
}

// ================================================================
//  API 4 — 鼠标右键单击
// ================================================================

extern "C" INPUT_API int MouseClickRight(void) {
    SetInputError("");

    INPUT inputs[2] = {};

    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;

    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;

    return SendInputArray(inputs, 2);
}

// ================================================================
//  API 5 — 鼠标中键单击
// ================================================================

extern "C" INPUT_API int MouseClickMiddle(void) {
    SetInputError("");

    INPUT inputs[2] = {};

    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;

    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;

    return SendInputArray(inputs, 2);
}

// ================================================================
//  API 6 — 鼠标左键双击
// ================================================================

extern "C" INPUT_API int MouseDoubleClickLeft(void) {
    SetInputError("");

    INPUT inputs[4] = {};

    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;

    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;

    inputs[2].type = INPUT_MOUSE;
    inputs[2].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;

    inputs[3].type = INPUT_MOUSE;
    inputs[3].mi.dwFlags = MOUSEEVENTF_LEFTUP;

    return SendInputArray(inputs, 4);
}

// ================================================================
//  API 7 — 鼠标按下
// ================================================================
//  button: 0=左键, 1=右键, 2=中键, 3=侧键X1, 4=侧键X2

extern "C" INPUT_API int MouseDown(int button) {

    SetInputError("");

    INPUT input = {};
    input.type = INPUT_MOUSE;

    switch (button) {
        case 0:  input.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;    break;
        case 1:  input.mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;   break;
        case 2:  input.mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;  break;
        case 3:  input.mi.dwFlags = MOUSEEVENTF_XDOWN;
                  input.mi.mouseData = XBUTTON1;             break;
        case 4:  input.mi.dwFlags = MOUSEEVENTF_XDOWN;
                  input.mi.mouseData = XBUTTON2;             break;
        default: return InputError(INPUT_ERR_PARAM,
                     "Invalid button: " + std::to_string(button));
    }

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 8 — 鼠标释放
// ================================================================

extern "C" INPUT_API int MouseUp(int button) {

    SetInputError("");

    INPUT input = {};
    input.type = INPUT_MOUSE;

    switch (button) {
        case 0:  input.mi.dwFlags = MOUSEEVENTF_LEFTUP;     break;
        case 1:  input.mi.dwFlags = MOUSEEVENTF_RIGHTUP;    break;
        case 2:  input.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;   break;
        case 3:  input.mi.dwFlags = MOUSEEVENTF_XUP;
                  input.mi.mouseData = XBUTTON1;             break;
        case 4:  input.mi.dwFlags = MOUSEEVENTF_XUP;
                  input.mi.mouseData = XBUTTON2;             break;
        default: return InputError(INPUT_ERR_PARAM,
                     "Invalid button: " + std::to_string(button));
    }

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 9 — 鼠标滚轮
// ================================================================
//  direction: 正=向上滚 (WHEEL_DELTA=120 的倍数), 负=向下滚
//  常用: 120 滚一行, -120 反向滚一行

extern "C" INPUT_API int MouseScroll(int amount) {

    SetInputError("");

    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_WHEEL;
    input.mi.mouseData = (DWORD)amount;

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 10 — 鼠标水平滚轮
// ================================================================

extern "C" INPUT_API int MouseScrollHorizontal(int amount) {

    SetInputError("");

    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
    input.mi.mouseData = (DWORD)amount;

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 11 — 移动鼠标到坐标并点击
// ================================================================

/*
 * MouseMoveAndClick
 *   移动鼠标到 (x, y) 然后执行点击。
 *   button: 0=左键, 1=右键, 2=中键
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int MouseMoveAndClick(int x, int y, int button) {

    SetInputError("");

    INPUT inputs[3] = {};

    // 移动
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi = MakeAbsoluteMouse(x, y);

    // 按下
    inputs[1].type = INPUT_MOUSE;
    switch (button) {
        case 0:  inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;   break;
        case 1:  inputs[1].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;  break;
        case 2:  inputs[1].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN; break;
        default: return InputError(INPUT_ERR_PARAM,
                     "Invalid button: " + std::to_string(button));
    }

    // 释放
    inputs[2].type = INPUT_MOUSE;
    switch (button) {
        case 0:  inputs[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;    break;
        case 1:  inputs[2].mi.dwFlags = MOUSEEVENTF_RIGHTUP;   break;
        case 2:  inputs[2].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;  break;
    }

    return SendInputArray(inputs, 3);
}

// ================================================================
//  API 12 — 鼠标拖拽
// ================================================================
//  从 (x1, y1) 按下左键拖到 (x2, y2) 后释放
//  steps: 拖拽路径分段数（越大越平滑，建议 10~50，0 表示不分段）

extern "C" INPUT_API int MouseDrag(int x1, int y1, int x2, int y2, int steps) {

    SetInputError("");

    if (steps < 0) {
        return InputError(INPUT_ERR_PARAM, "steps must be >= 0");
    }

    std::vector<INPUT> inputs;
    inputs.reserve(2 + (size_t)steps + 2);

    // 1. 移动到起点
    INPUT move1 = {};
    move1.type = INPUT_MOUSE;
    move1.mi = MakeAbsoluteMouse(x1, y1);
    inputs.push_back(move1);

    // 2. 按下左键
    INPUT down = {};
    down.type = INPUT_MOUSE;
    down.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    inputs.push_back(down);

    // 3. 分步拖拽（平滑路径）
    if (steps > 0) {
        for (int i = 1; i <= steps; i++) {
            int cx = x1 + (int)((double)(x2 - x1) * i / (steps + 1) + 0.5);
            int cy = y1 + (int)((double)(y2 - y1) * i / (steps + 1) + 0.5);

            INPUT dragStep = {};
            dragStep.type = INPUT_MOUSE;
            dragStep.mi = MakeAbsoluteMouse(cx, cy);
            dragStep.mi.dwFlags |= MOUSEEVENTF_LEFTDOWN;
            inputs.push_back(dragStep);
        }
    }

    // 4. 移动到终点
    INPUT move2 = {};
    move2.type = INPUT_MOUSE;
    move2.mi = MakeAbsoluteMouse(x2, y2);
    move2.mi.dwFlags |= MOUSEEVENTF_LEFTDOWN;
    inputs.push_back(move2);

    // 5. 释放左键
    INPUT up = {};
    up.type = INPUT_MOUSE;
    up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    inputs.push_back(up);

    return SendInputArray(inputs.data(), (int)inputs.size());
}

// ================================================================
//  API 13 — 获取鼠标当前位置
// ================================================================

extern "C" INPUT_API int GetMousePos(int* outX, int* outY) {

    SetInputError("");

    if (!outX || !outY) {
        return InputError(INPUT_ERR_PARAM, "outX or outY is null");
    }

    POINT pt;
    if (!GetCursorPos(&pt)) {
        return InputError(INPUT_ERR_SEND_INPUT, "GetCursorPos failed");
    }

    *outX = (int)pt.x;
    *outY = (int)pt.y;
    return INPUT_OK;
}

// ================================================================
//  API 14 — 键盘按下 (虚拟键码)
// ================================================================
//  vkCode: Windows 虚拟键码 (VK_* 系列)
//  参考: https://learn.microsoft.com/en-us/windows/win32/inputdev/virtual-key-codes
//  例: VK_RETURN=13, VK_ESCAPE=27, VK_SPACE=32, VK_TAB=9,
//      'A'-'Z' = 65-90, '0'-'9' = 48-57, F1-F12 = 112-123

static WORD VkScanToInput(WORD vkCode) {
    return (WORD)MapVirtualKeyA(vkCode, MAPVK_VK_TO_VSC);
}

extern "C" INPUT_API int KeyDown(int vkCode) {
    SetInputError("");

    INPUT input = {};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = (WORD)vkCode;
    input.ki.wScan = VkScanToInput((WORD)vkCode);
    input.ki.dwFlags = 0; // 按下
    // 对于扩展键需要 KEYEVENTF_EXTENDEDKEY
    if (vkCode == VK_INSERT || vkCode == VK_DELETE ||
        vkCode == VK_HOME || vkCode == VK_END ||
        vkCode == VK_PRIOR || vkCode == VK_NEXT ||
        vkCode == VK_LEFT || vkCode == VK_RIGHT ||
        vkCode == VK_UP || vkCode == VK_DOWN ||
        vkCode == VK_SNAPSHOT ||
        (vkCode >= VK_NUMLOCK && vkCode <= VK_DIVIDE)) {
        input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 15 — 键盘释放 (虚拟键码)
// ================================================================

extern "C" INPUT_API int KeyUp(int vkCode) {
    SetInputError("");

    INPUT input = {};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = (WORD)vkCode;
    input.ki.wScan = VkScanToInput((WORD)vkCode);
    input.ki.dwFlags = KEYEVENTF_KEYUP;

    if (vkCode == VK_INSERT || vkCode == VK_DELETE ||
        vkCode == VK_HOME || vkCode == VK_END ||
        vkCode == VK_PRIOR || vkCode == VK_NEXT ||
        vkCode == VK_LEFT || vkCode == VK_RIGHT ||
        vkCode == VK_UP || vkCode == VK_DOWN ||
        vkCode == VK_SNAPSHOT ||
        (vkCode >= VK_NUMLOCK && vkCode <= VK_DIVIDE)) {
        input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 16 — 键盘敲击 (按下 + 释放)
// ================================================================

extern "C" INPUT_API int KeyTap(int vkCode) {
    SetInputError("");

    int ret = KeyDown(vkCode);
    if (ret != INPUT_OK) return ret;

    // 加微小延迟让底层驱动处理
    Sleep(1);

    return KeyUp(vkCode);
}

// ================================================================
//  API 17 — 组合键 (修饰键 + 普通键)
// ================================================================
//  mods: 修饰键掩码（可按位或组合）
//     1 = Ctrl
//     2 = Alt
//     4 = Shift
//     8 = Win
//  vkCode: 目标键虚拟键码
//  例: KeyCombo(1, 'C') = Ctrl+C
//       KeyCombo(5, VK_TAB) = Ctrl+Shift+Tab

extern "C" INPUT_API int KeyCombo(int mods, int vkCode) {
    SetInputError("");

    std::vector<INPUT> inputs;

    // 修饰键：先按下的先释放（后进先出也行，Win 不敏感）
    if (mods & 8) { // Win
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_LWIN;
        inputs.push_back(in);
    }
    if (mods & 2) { // Alt
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_MENU;
        inputs.push_back(in);
    }
    if (mods & 1) { // Ctrl
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_CONTROL;
        inputs.push_back(in);
    }
    if (mods & 4) { // Shift
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_SHIFT;
        inputs.push_back(in);
    }

    // 目标键按下
    INPUT keyDown = {};
    keyDown.type = INPUT_KEYBOARD;
    keyDown.ki.wVk = (WORD)vkCode;
    keyDown.ki.wScan = VkScanToInput((WORD)vkCode);
    inputs.push_back(keyDown);

    // 目标键释放
    INPUT keyUp = {};
    keyUp.type = INPUT_KEYBOARD;
    keyUp.ki.wVk = (WORD)vkCode;
    keyUp.ki.wScan = VkScanToInput((WORD)vkCode);
    keyUp.ki.dwFlags = KEYEVENTF_KEYUP;
    inputs.push_back(keyUp);

    // 修饰键释放（逆序）
    if (mods & 4) {
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_SHIFT;
        in.ki.dwFlags = KEYEVENTF_KEYUP;
        inputs.push_back(in);
    }
    if (mods & 1) {
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_CONTROL;
        in.ki.dwFlags = KEYEVENTF_KEYUP;
        inputs.push_back(in);
    }
    if (mods & 2) {
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_MENU;
        in.ki.dwFlags = KEYEVENTF_KEYUP;
        inputs.push_back(in);
    }
    if (mods & 8) {
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = VK_LWIN;
        in.ki.dwFlags = KEYEVENTF_KEYUP;
        inputs.push_back(in);
    }

    return SendInputArray(inputs.data(), (int)inputs.size());
}

// ================================================================
//  API 18 — 输入 Unicode 文本
// ================================================================
//  通过 KEYEVENTF_UNICODE 发送 Unicode 字符，支持中文等。
//  text: UTF-8 编码的字符串
//  textLen: 字符串长度（-1 表示 \0 结尾）

extern "C" INPUT_API int KeyTypeText(const char* text, int textLen) {
    SetInputError("");

    if (!text) {
        return InputError(INPUT_ERR_PARAM, "text is null");
    }

    int len = textLen;
    if (len < 0) {
        len = (int)strlen(text);
    }
    if (len == 0) return INPUT_OK;

    // UTF-8 -> UTF-16 (wchar_t)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, text, len, NULL, 0);
    if (wlen <= 0) {
        return InputError(INPUT_ERR_PARAM, "UTF-8 to UTF-16 conversion failed");
    }

    std::vector<WCHAR> wbuf(wlen + 1);
    MultiByteToWideChar(CP_UTF8, 0, text, len, wbuf.data(), wlen);
    wbuf[wlen] = 0;

    std::vector<INPUT> inputs;
    inputs.reserve((size_t)wlen * 2);

    for (int i = 0; i < wlen; i++) {
        INPUT down = {};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = wbuf[i];
        down.ki.dwFlags = KEYEVENTF_UNICODE;

        INPUT up = {};
        up.type = INPUT_KEYBOARD;
        up.ki.wScan = wbuf[i];
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;

        inputs.push_back(down);
        inputs.push_back(up);
    }

    return SendInputArray(inputs.data(), (int)inputs.size());
}

// ================================================================
//  API 19 — 通过扫描码发送按键（绕过键盘布局）
// ================================================================
//  直接使用硬件扫描码，不经过键盘布局翻译，适合游戏场景。
//  scancode: 硬件扫描码 (Set 1 或 Set 2 均可)
//  extended: 是否为扩展键 (0=普通, 1=扩展键如方向键等)

extern "C" INPUT_API int KeyTapByScanCode(int scancode, int extended) {

    SetInputError("");

    INPUT inputs[2] = {};

    // 按下
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wScan = (WORD)scancode;
    inputs[0].ki.dwFlags = KEYEVENTF_SCANCODE;
    if (extended) inputs[0].ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;

    // 释放
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wScan = (WORD)scancode;
    inputs[1].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    if (extended) inputs[1].ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;

    return SendInputArray(inputs, 2);
}

// ================================================================
//  API 20 — 获取键状态
// ================================================================
//  vkCode: 虚拟键码
//  返回: 1=按下, 0=未按下, <0=错误

extern "C" INPUT_API int IsKeyDown(int vkCode) {

    SetInputError("");

    SHORT state = GetAsyncKeyState((int)vkCode);
    return (state & 0x8000) ? 1 : 0;
}

// ================================================================
//  API 21 — 获取鼠标按键状态
// ================================================================
//  button: 0=左键, 1=右键, 2=中键
//  返回: 1=按下, 0=未按下, <0=错误

extern "C" INPUT_API int IsMouseButtonDown(int button) {
    SetInputError("");
    int vk;
    switch (button) {
        case 0: vk = VK_LBUTTON; break;
        case 1: vk = VK_RBUTTON; break;
        case 2: vk = VK_MBUTTON; break;
        default: return InputError(INPUT_ERR_PARAM,
                    "Invalid button: " + std::to_string(button));
    }

    SHORT state = GetAsyncKeyState(vk);
    return (state & 0x8000) ? 1 : 0;
}

// ================================================================
//  API 22 — 连续多次按键
// ================================================================
//  按同一个键 count 次，每次间隔 intervalMs 毫秒

extern "C" INPUT_API int KeyTapMulti(int vkCode, int count, int intervalMs) {
    SetInputError("");

    if (count <= 0) {
        return InputError(INPUT_ERR_PARAM, "count must be > 0");
    }

    int ret = INPUT_OK;
    for (int i = 0; i < count; i++) {
        ret = KeyTap(vkCode);
        if (ret != INPUT_OK) break;
        if (i < count - 1 && intervalMs > 0) {
            Sleep((DWORD)intervalMs);
        }
    }
    return ret;
}

// ================================================================
//  API 23 — 键盘修饰键单独按下/释放
// ================================================================
//  按住 Ctrl/Alt/Shift/Win 不放（用于配合其他操作）
//  mod: 1=Ctrl, 2=Alt, 4=Shift, 8=Win

extern "C" INPUT_API int KeyModDown(int mod) {
    SetInputError("");

    INPUT input = {};
    input.type = INPUT_KEYBOARD;

    switch (mod) {
        case 1: input.ki.wVk = VK_CONTROL; break;
        case 2: input.ki.wVk = VK_MENU;    break;
        case 4: input.ki.wVk = VK_SHIFT;   break;
        case 8: input.ki.wVk = VK_LWIN;    break;
        default: return InputError(INPUT_ERR_PARAM,
                     "Invalid mod: " + std::to_string(mod));
    }

    return SendInputArray(&input, 1);
}

extern "C" INPUT_API int KeyModUp(int mod) {
    SetInputError("");

    INPUT input = {};
    input.type = INPUT_KEYBOARD;

    switch (mod) {
        case 1: input.ki.wVk = VK_CONTROL; break;
        case 2: input.ki.wVk = VK_MENU;    break;
        case 4: input.ki.wVk = VK_SHIFT;   break;
        case 8: input.ki.wVk = VK_LWIN;    break;
        default: return InputError(INPUT_ERR_PARAM,
                     "Invalid mod: " + std::to_string(mod));
    }
    input.ki.dwFlags = KEYEVENTF_KEYUP;

    return SendInputArray(&input, 1);
}

// ================================================================
//  API 24 — 获取窗口客户区左上角的屏幕坐标
// ================================================================
//  用于将客户区坐标转换为屏幕坐标。
//  返回: 0=成功, <0=失败

extern "C" INPUT_API int GetWindowClientOrigin(void* hwnd, int* outX, int* outY) {

    SetInputError("");

    if (!hwnd || !outX || !outY) {
        return InputError(INPUT_ERR_PARAM, "hwnd, outX or outY is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }

    POINT pt = { 0, 0 };
    if (!ClientToScreen(h, &pt)) {
        return InputError(INPUT_ERR_SEND_INPUT, "ClientToScreen failed");
    }

    *outX = (int)pt.x;
    *outY = (int)pt.y;
    return INPUT_OK;
}

// ================================================================
//  内部: 将客户区坐标转为屏幕坐标
// ================================================================
static bool ClientToScreenInternal(HWND hwnd, int clientX, int clientY, int& screenX, int& screenY) {
    POINT pt = { clientX, clientY };
    if (!ClientToScreen(hwnd, &pt)) {
        SetInputError("ClientToScreen failed");
        return false;
    }
    screenX = (int)pt.x;
    screenY = (int)pt.y;
    return true;
}

// ================================================================
//  内部: 确保窗口在前台（不强制激活，仅最小化时恢复）
// ================================================================
static void EnsureWindowVisible(HWND hwnd) {
    if (!IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    }
    // 可选: 将窗口提到最前 (使用 AttachThreadInput + SetForegroundWindow 技巧)
    // 这里采用非侵入式方式: 仅恢复最小化，不强制抢焦点
}

// ================================================================
//  API 25 — 移动鼠标到窗口客户区坐标
// ================================================================

/*
 * MouseMoveInWindow
 *   将鼠标移动到指定窗口的客户区坐标 (clientX, clientY)。
 *   自动将客户区坐标转换为屏幕坐标。
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int MouseMoveInWindow(void* hwnd, int clientX, int clientY) {
    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    return MouseMoveTo(screenX, screenY);
}

// ================================================================
//  API 26 — 在窗口客户区坐标处左键单击
// ================================================================

/*
 * LeftClickInWindow
 *   鼠标移动到窗口客户区 (clientX, clientY) 并执行左键单击。
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int LeftClickInWindow(void* hwnd, int clientX, int clientY) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    return MouseMoveAndClick(screenX, screenY, 0);
}

// ================================================================
//  API 27 — 在窗口客户区坐标处右键单击
// ================================================================

extern "C" INPUT_API int RightClickInWindow(void* hwnd, int clientX, int clientY) {
    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    return MouseMoveAndClick(screenX, screenY, 1);
}

// ================================================================
//  API 28 — 在窗口客户区坐标处中键单击
// ================================================================

extern "C" INPUT_API int MiddleClickInWindow(void* hwnd, int clientX, int clientY) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    return MouseMoveAndClick(screenX, screenY, 2);
}

// ================================================================
//  API 29 — 在窗口客户区坐标处双击左键
// ================================================================

extern "C" INPUT_API int DoubleClickInWindow(void* hwnd, int clientX, int clientY) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    INPUT inputs[5] = {};

    // 移动到目标位置
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi = MakeAbsoluteMouse(screenX, screenY);

    // 双击: 按下-释放-按下-释放
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;

    inputs[2].type = INPUT_MOUSE;
    inputs[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;

    inputs[3].type = INPUT_MOUSE;
    inputs[3].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;

    inputs[4].type = INPUT_MOUSE;
    inputs[4].mi.dwFlags = MOUSEEVENTF_LEFTUP;

    return SendInputArray(inputs, 5);
}

// ================================================================
//  API 30 — 在窗口客户区坐标处通用点击 (带按钮选择)
// ================================================================
//  button: 0=左键, 1=右键, 2=中键

extern "C" INPUT_API int ClickInWindow(void* hwnd, int clientX, int clientY, int button) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    return MouseMoveAndClick(screenX, screenY, button);
}

// ================================================================
//  API 31 — 在窗口客户区拖拽
// ================================================================
//  从客户区 (x1, y1) 按下左键拖到 (x2, y2) 后释放
//  steps: 分段数 (建议 10~50, 0 不分段)

extern "C" INPUT_API int MouseDragInWindow(void* hwnd,
    int x1, int y1, int x2, int y2, int steps) {
    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    if (steps < 0) {
        return InputError(INPUT_ERR_PARAM, "steps must be >= 0");
    }
    EnsureWindowVisible(h);

    int sx1 = 0, sy1 = 0, sx2 = 0, sy2 = 0;
    if (!ClientToScreenInternal(h, x1, y1, sx1, sy1) ||
        !ClientToScreenInternal(h, x2, y2, sx2, sy2)) {
        return INPUT_ERR_SEND_INPUT;
    }

    return MouseDrag(sx1, sy1, sx2, sy2, steps);
}

// ================================================================
//  API 32 — 在窗口客户区坐标处执行鼠标滚轮
// ================================================================
//  先移动到窗口客户区 (clientX, clientY)，然后执行滚轮
//  amount: 120 向上滚动, -120 向下滚动

extern "C" INPUT_API int MouseScrollInWindow(void* hwnd, int clientX, int clientY, int amount) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }
    EnsureWindowVisible(h);

    int screenX = 0, screenY = 0;
    if (!ClientToScreenInternal(h, clientX, clientY, screenX, screenY)) {
        return INPUT_ERR_SEND_INPUT;
    }

    INPUT inputs[2] = {};

    // 移动
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi = MakeAbsoluteMouse(screenX, screenY);

    // 滚轮
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_WHEEL;
    inputs[1].mi.mouseData = (DWORD)amount;

    return SendInputArray(inputs, 2);
}

// ================================================================
//  API 33 — 向窗口发送按键（先切换到窗口再按键）
// ================================================================
//  恢复窗口并移到前台，然后执行按键操作。
//  适合游戏窗口场景：先把窗口拉起来再按键。

/*
 * KeyTapToWindow
 *   切换到指定窗口，然后执行按键。
 *   hwnd: 目标窗口句柄
 *   vkCode: 虚拟键码 (VK_*)
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int KeyTapToWindow(void* hwnd, int vkCode) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }

    // 恢复最小化并尝试置为前台
    if (IsIconic(h)) {
        ShowWindow(h, SW_RESTORE);
    }
    SetForegroundWindow(h);
    Sleep(50); // 等系统完成窗口切换

    return KeyTap(vkCode);
}

// ================================================================
//  API 34 — 向窗口发送组合键
// ================================================================

extern "C" INPUT_API int KeyComboToWindow(void* hwnd, int mods, int vkCode) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }

    if (IsIconic(h)) {
        ShowWindow(h, SW_RESTORE);
    }
    SetForegroundWindow(h);
    Sleep(50);

    return KeyCombo(mods, vkCode);
}

// ================================================================
//  API 35 — 向窗口发送 Unicode 文本
// ================================================================

extern "C" INPUT_API int KeyTypeTextToWindow(void* hwnd, const char* text, int textLen) {

    SetInputError("");

    if (!hwnd) {
        return InputError(INPUT_ERR_PARAM, "hwnd is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }

    if (IsIconic(h)) {
        ShowWindow(h, SW_RESTORE);
    }
    SetForegroundWindow(h);
    Sleep(50);

    return KeyTypeText(text, textLen);
}

// ================================================================
//  API 36 — 获取窗口客户区鼠标位置（相对于窗口的位置）
// ================================================================

/*
 * GetMousePosInWindow
 *   获取鼠标在指定窗口客户区内的相对坐标。
 *   如果鼠标不在窗口内，返回坐标可能为负数或超出窗口范围。
 *   outClientX, outClientY: [out] 客户区坐标
 *   返回: 0=成功, <0=失败
 */
extern "C" INPUT_API int GetMousePosInWindow(void* hwnd, int* outClientX, int* outClientY) {
    SetInputError("");

    if (!hwnd || !outClientX || !outClientY) {
        return InputError(INPUT_ERR_PARAM, "hwnd, outClientX or outClientY is null");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return InputError(INPUT_ERR_PARAM, "Invalid window handle");
    }

    POINT pt;
    if (!GetCursorPos(&pt)) {
        return InputError(INPUT_ERR_SEND_INPUT, "GetCursorPos failed");
    }

    if (!ScreenToClient(h, &pt)) {
        return InputError(INPUT_ERR_SEND_INPUT, "ScreenToClient failed");
    }

    *outClientX = (int)pt.x;
    *outClientY = (int)pt.y;
    return INPUT_OK;
}


