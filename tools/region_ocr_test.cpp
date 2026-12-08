// region_ocr_test.cpp — 验证 OcrFindTextFromBytesRegion (v2.1.0)
// GDI+ 生成含两行文字的 PNG (HELLO 上半 / WORLD 下半),
// 对比整图识别与区域识别: 区域版应只识别区域内文字行。
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

typedef const char* (*FnGetVersion)();
typedef int (*FnOcrInit)();
typedef int (*FnOcrFindTextFromBytes)(const unsigned char*, int, const char*, char*, int*);
typedef int (*FnOcrFindTextFromBytesRegion)(const unsigned char*, int, int, int, int, int, char*, int*);

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);   // 无缓冲, 重定向时逐条可见
    const char* dllPath = (argc > 1) ? argv[1] : "opencv_findimage.dll";
    printf("stage 0: loading...\n");
    HMODULE h = LoadLibraryA(dllPath);
    if (!h) { printf("FAIL load gle=%lu\n", GetLastError()); return 1; }
    printf("stage 1: loaded\n");

    auto fnVersion = (FnGetVersion)GetProcAddress(h, "FindImageGetVersion");
    auto fnOcrInit = (FnOcrInit)GetProcAddress(h, "OcrInit");
    auto fnFind    = (FnOcrFindTextFromBytes)GetProcAddress(h, "OcrFindTextFromBytes");
    auto fnFindReg = (FnOcrFindTextFromBytesRegion)GetProcAddress(h, "OcrFindTextFromBytesRegion");
    printf("version=%s  find=%d region=%d\n",
           fnVersion(), fnFind ? 1 : 0, fnFindReg ? 1 : 0);
    if (!fnFindReg) { printf("FAIL: OcrFindTextFromBytesRegion not exported\n"); return 1; }
    if (fnOcrInit() != 0) { printf("FAIL: OcrInit\n"); return 1; }
    printf("stage 2: ocr inited\n");

    // ---- GDI+ 生成 300x240 PNG: HELLO(y=20) / WORLD(y=150) ----
    Gdiplus::GdiplusStartupInput si;
    ULONG_PTR gdp;
    if (Gdiplus::GdiplusStartup(&gdp, &si, nullptr) != 0) { printf("FAIL gdi+\n"); return 1; }
    printf("stage 3: gdi+ started\n");
    {
        Gdiplus::Bitmap bmp(300, 240, PixelFormat24bppRGB);
        Gdiplus::Graphics g(&bmp);
        g.Clear(Gdiplus::Color(255, 255, 255, 255));
        Gdiplus::SolidBrush black(Gdiplus::Color(255, 0, 0, 0));
        Gdiplus::FontFamily ff(L"Arial");
        Gdiplus::Font font(&ff, 32, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.DrawString(L"HELLO", -1, &font, Gdiplus::PointF(20, 20), &black);
        g.DrawString(L"WORLD", -1, &font, Gdiplus::PointF(20, 150), &black);

        // 动态查 PNG encoder CLSID (硬编码 CLSID 在部分环境 Save 返回 Win32Error)
        CLSID pngClsid;
        {
            UINT num = 0, sz = 0;
            Gdiplus::GetImageEncodersSize(&num, &sz);
            std::vector<char> encBuf(sz);
            Gdiplus::ImageCodecInfo* encoders = (Gdiplus::ImageCodecInfo*)encBuf.data();
            Gdiplus::GetImageEncoders(num, sz, encoders);
            bool found = false;
            for (UINT i = 0; i < num; i++) {
                if (wcscmp(encoders[i].MimeType, L"image/png") == 0) {
                    pngClsid = encoders[i].Clsid;
                    found = true;
                    break;
                }
            }
            if (!found) { printf("FAIL: png encoder not found\n"); return 1; }
        }

        IStream* stream = nullptr;
        CreateStreamOnHGlobal(nullptr, TRUE, &stream);
        Gdiplus::Status saveStatus = bmp.Save(stream, &pngClsid, nullptr);
        if (saveStatus != Gdiplus::Ok) { printf("FAIL: bmp.Save status=%d\n", (int)saveStatus); return 1; }
        STATSTG stg = {};
        stream->Stat(&stg, STATFLAG_NONAME);
        std::vector<unsigned char> pngBytes(stg.cbSize.LowPart);
        LARGE_INTEGER zero = {};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        ULONG read = 0;
        stream->Read(pngBytes.data(), (ULONG)pngBytes.size(), &read);
        pngBytes.resize(read);
        stream->Release();
        Gdiplus::GdiplusShutdown(gdp);
        printf("stage 4: png generated %zu bytes\n", pngBytes.size());

        // ---- 整图识别 ----
        char buf[2048]; int size = sizeof(buf);
        int r1 = fnFind(pngBytes.data(), (int)pngBytes.size(), nullptr, buf, &size);
        printf("full image   (r=%d): [%s]\n", r1, r1 == 0 ? buf : "(failed)");

        // ---- 区域: 下半部 (只应出 WORLD) ----
        char buf2[2048]; int size2 = sizeof(buf2);
        int r2 = fnFindReg(pngBytes.data(), (int)pngBytes.size(),
                           0, 130, 300, 100, buf2, &size2);
        printf("region-bottom(r=%d): [%s]\n", r2, r2 == 0 ? buf2 : "(failed)");

        // ---- 区域: 上半部 (只应出 HELLO) ----
        char buf3[2048]; int size3 = sizeof(buf3);
        int r3 = fnFindReg(pngBytes.data(), (int)pngBytes.size(),
                           0, 0, 300, 100, buf3, &size3);
        printf("region-top   (r=%d): [%s]\n", r3, r3 == 0 ? buf3 : "(failed)");

        int fail = 0;
        if (r1 != 0) { printf("FAIL: full-image ocr\n"); fail++; }
        if (!(r2 == 0 && strstr(buf2, "HELLO") == nullptr)) { printf("FAIL: region-bottom must not contain HELLO\n"); fail++; }
        if (!(r3 == 0 && strstr(buf3, "WORLD") == nullptr)) { printf("FAIL: region-top must not contain WORLD\n"); fail++; }

        printf("\n===== %s (failures: %d) =====\n",
               fail == 0 ? "ALL PASS" : "HAS FAILURES", fail);
        FreeLibrary(h);
        return fail == 0 ? 0 : 2;
    }
}
