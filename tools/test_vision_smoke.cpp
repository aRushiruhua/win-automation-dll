// vision_ops 冒烟测试: LoadLibrary 动态调用 DLL 导出函数
// 合成图: 黑底 + 红色圆环(张力环) + 蓝色实心圆(HSV blob) + 白色长条(形态学对照)
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <vector>

#pragma pack(push, 8)
typedef struct { float centerX, centerY, width, height, confidence; int classId, reserved; } FishDetResult;
typedef struct { int centerX, centerY, area, boundX, boundY, boundW, boundH, meanH, meanS, meanV, reserved; } HsvBlob;
typedef struct { int centerX, centerY, area, boundX, boundY, boundW, boundH; float circularity, solidity, extent, aspect; int reserved[2]; } ShapeInfo;
typedef struct { float centerX, centerY, radius, fillRatio, angleDeg; int area, reserved[3]; } TensionRingInfo;
#pragma pack(pop)

int main() {
    HMODULE dll = LoadLibraryA("opencv_findimage.dll");
    if (!dll) { printf("FAIL: LoadLibrary err=%lu\n", GetLastError()); return 1; }

    // 显式 typedef（分行带注释, 与 DLL API 参数一一对应）
    typedef int(__cdecl* HsvBlobFn)(
        const uint8_t*,                   // bgraPixels
        int, int,                         // width, height
        int, int, int, int,               // region x,y,w,h
        int, int, int, int, int, int,     // hMin,hMax, sMin,sMax, vMin,vMax
        int,                              // minArea
        HsvBlob*, int, int*);             // blobs, maxBlobs, outCount
    typedef int(__cdecl* ShapeFn)(
        const uint8_t*,                   // bgraPixels
        int, int,                         // width, height
        int, int, int, int,               // region x,y,w,h
        int, int, int, int, int, int,     // hMin,hMax, sMin,sMax, vMin,vMax
        int, int, int,                    // closeKernel, minArea, maxArea
        int, int, int, int, int,         // 5 个千分位形状阈值
        ShapeInfo*, int, int*);           // shapes, maxShapes, outCount
    typedef int(__cdecl* RingFn)(
        const uint8_t*,                   // bgraPixels
        int, int,                         // width, height
        int, int, int, int,               // region x,y,w,h
        int, int, int, int, int, int,     // hMin,hMax, sMin,sMax, vMin,vMax
        int, int,                         // closeKernel, minArea
        TensionRingInfo*);                // outRing
    typedef int(__cdecl* DetInitFn)(const char*, int, int);
    typedef const char*(__cdecl* ErrFn)();

    auto hsvBlob = (HsvBlobFn)(void*)GetProcAddress(dll, "FindColorBlobHSV");
    auto shape   = (ShapeFn)(void*)GetProcAddress(dll, "FindShapeFiltered");
    auto ring    = (RingFn)(void*)GetProcAddress(dll, "TensionRingFromBGRA");
    auto detInit = (DetInitFn)(void*)GetProcAddress(dll, "FishDetInit");
    auto detErr  = (ErrFn)(void*)GetProcAddress(dll, "VisionGetLastError");

    // 400x300 BGRA 黑底
    const int W = 400, H = 300;
    std::vector<uint8_t> px(W * H * 4, 0);

    auto setPx = [&](int x, int y, uint8_t b, uint8_t g, uint8_t r) {
        uint8_t* p = &px[(y * W + x) * 4];
        p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
    };

    // 红色圆环: 圆心(280,150) 半径60 厚10 — BGR(40,40,220)
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            double d = hypot(x - 280.0, y - 150.0);
            if (fabs(d - 60) < 5) setPx(x, y, 40, 40, 220);
        }
    // 蓝色实心圆: 圆心(80,80) 半径30 — BGR(200,60,20)
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (hypot(x - 80.0, y - 80.0) < 30) setPx(x, y, 200, 60, 20);
    // 白色长条: (20,220)-(200,240) — BGR(255,255,255)
    for (int y = 220; y <= 240; y++)
        for (int x = 20; x <= 200; x++) setPx(x, y, 255, 255, 255);

    int fails = 0;

    // --- 测试1: HSV blob 红色环绕 (hMin=160 > hMax=10) ---
    HsvBlob blobs[8]; int cnt = 0;
    int r1 = hsvBlob(px.data(), W, H, 0, 0, 0, 0,
                     160, 10, 80, 255, 80, 255, 100,
                     blobs, 8, &cnt);
    printf("T1 红色环绕blob: ret=%d cnt=%d center=(%d,%d) area=%d\n",
           r1, cnt, r1 > 0 ? blobs[0].centerX : -1, r1 > 0 ? blobs[0].centerY : -1, r1 > 0 ? blobs[0].area : 0);
    if (r1 != 1 || cnt != 1 || abs(blobs[0].centerX - 280) > 3 || abs(blobs[0].centerY - 150) > 3) { printf("  -> FAIL\n"); fails++; }

    // --- 测试2: HSV blob 蓝色 (H 100~130) ---
    int r2 = hsvBlob(px.data(), W, H, 0, 0, 0, 0,
                     100, 130, 80, 255, 80, 255, 100,
                     blobs, 8, &cnt);
    printf("T2 蓝色blob: ret=%d cnt=%d center=(%d,%d) area=%d\n",
           r2, cnt, r2 > 0 ? blobs[0].centerX : -1, r2 > 0 ? blobs[0].centerY : -1, r2 > 0 ? blobs[0].area : 0);
    if (r2 != 1 || abs(blobs[0].centerX - 80) > 3 || abs(blobs[0].centerY - 80) > 3) { printf("  -> FAIL\n"); fails++; }

    // --- 测试3: 形态学筛选 — 白色长条 extent 高 + aspect ~ 9 ---
    ShapeInfo sh[8]; int scnt = 0;
    int r3 = shape(px.data(), W, H, 0, 0, 0, 0,
                   0, 179, 0, 40, 200, 255,   // 白色: S低 V高
                   3, 100, 0, 0, 0, 0, 0, 0,
                   sh, 8, &scnt);
    printf("T3 白色长条: ret=%d cnt=%d aspect=%.2f extent=%.2f area=%d\n",
           r3, scnt, r3 > 0 ? sh[0].aspect : 0, r3 > 0 ? sh[0].extent : 0, r3 > 0 ? sh[0].area : 0);
    if (r3 != 1 || sh[0].aspect < 6 || sh[0].aspect > 12) { printf("  -> FAIL\n"); fails++; }

    // --- 测试4: 张力环 — 红环半径~60 ---
    TensionRingInfo ringInfo = {};
    int r4 = ring(px.data(), W, H, 0, 0, 0, 0,
                  160, 10, 80, 255, 80, 255, 5, 200, &ringInfo);
    printf("T4 张力环: ret=%d center=(%.1f,%.1f) radius=%.1f fill=%.2f angle=%.1f\n",
           r4, ringInfo.centerX, ringInfo.centerY, ringInfo.radius, ringInfo.fillRatio, ringInfo.angleDeg);
    if (r4 != 1 || fabsf(ringInfo.radius - 62.5f) > 5 || fabsf(ringInfo.centerX - 280) > 4) { printf("  -> FAIL\n"); fails++; }

    // --- 测试5: FishDetInit 错误路径 — 不存在的模型文件 ---
    int r5 = detInit("no_such_model.onnx", 0, 0);
    printf("T5 FishDetInit(不存在文件): ret=%d err=%s\n", r5, detErr());
    if (r5 != -2) { printf("  -> FAIL\n"); fails++; }

    printf("\n%s: %d fails\n", fails ? "RESULT FAIL" : "RESULT ALL PASS", fails);
    FreeLibrary(dll);
    return fails;
}
