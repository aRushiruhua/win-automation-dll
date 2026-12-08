#ifndef OPENCV_FINDIMAGE_H
#define OPENCV_FINDIMAGE_H

// 必须在包含 windows.h 之前定义，避免与 Windows API 冲突
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#endif

#ifdef OPENCV_FINDIMAGE_EXPORTS
#define FINDIMAGE_API __declspec(dllexport)
#else
#define FINDIMAGE_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

// 防止 windows.h 中的宏干扰 FindImage 符号名
#ifdef FindImage
#undef FindImage
#endif

// 匹配结果结构体
typedef struct {
    int x;          // 匹配中心点X坐标
    int y;          // 匹配中心点Y坐标
    double score;   // 匹配得分 (0.0 ~ 1.0)
} MatchResult;

// 颜色连通区域结构体（FindColorBlob 用）
typedef struct {
    int centerX;    // 区域中心X坐标
    int centerY;    // 区域中心Y坐标
    int area;       // 区域像素数
    int boundX;     // 边界框左上角X
    int boundY;     // 边界框左上角Y
    int boundW;     // 边界框宽度
    int boundH;     // 边界框高度
} ColorBlob;

// 轮廓信息结构体（EdgeDetect 用）
typedef struct {
    int centerX;    // 轮廓中心X坐标
    int centerY;    // 轮廓中心Y坐标
    int area;       // 轮廓面积
    int boundX;     // 边界框左上角X
    int boundY;     // 边界框左上角Y
    int boundW;     // 边界框宽度
    int boundH;     // 边界框高度
} ContourInfo;

// 旋转矩形结构体（朝向检测用）
// cv::minAreaRect 的结果，用于描述箭头/指针的方向
typedef struct {
    float centerX;  // 旋转矩形中心X坐标
    float centerY;  // 旋转矩形中心Y坐标
    float width;    // 旋转矩形宽度（OpenCV size.width，不一定是长边）
    float height;   // 旋转矩形高度（OpenCV size.height，不一定是长边）
    float angle;    // 旋转角度 (度)，OpenCV 4.x 约定: 0 ~ 90，水平轴到 width 边的顺时针角度
    // 朝向角度换算 (Go 端 DirectionFromRect 已自动处理):
    //   width >= height: direction = angle
    //   width <  height: direction = angle - 90
    //   归一化到 [0, 360): 0=右, 90=下, 180=左, 270=上
} RotatedRectInfo;

// ===== 单目标模板匹配（文件路径版本） =====
// screenPath:  屏幕截图路径 (大图)
// templatePath: 模板图片路径 (小图)
// threshold:   匹配阈值 (0.0 ~ 1.0, 建议0.8以上)
// method:      匹配方法 (0=TM_CCOEFF_NORMED, 1=TM_CCORR_NORMED, 2=TM_SQDIFF_NORMED)
// resultX:     [out] 匹配中心点X坐标
// resultY:     [out] 匹配中心点Y坐标
// matchScore:  [out] 匹配得分
// 返回值: 1=找到, 0=未找到, -1=错误(大图读取失败), -2=错误(模板图读取失败), -3=错误(匹配失败)
FINDIMAGE_API int FindImageOne(
    const char* screenPath,
    const char* templatePath,
    double* threshold,
    int method,
    int* resultX,
    int* resultY,
    double* matchScore
);

// ===== 多目标模板匹配（文件路径版本） =====
FINDIMAGE_API int FindImageMulti(
    const char* screenPath,
    const char* templatePath,
    double* threshold,
    int method,
    MatchResult* results,
    int maxResults,
    int* actualCount
);



// ===== 单目标模板匹配（BGRA 像素直查版本, v1.8.0 新增）=====
// 与 FindImageOneFromMemory 行为完全一致, 但屏幕图直接传 BGRA 像素+宽高,
// 跳过 PNG 解码, 用于实时流回调中每帧找图, 比 FromMemory 快 5~10 倍。
//
// bgraData:  屏幕图 BGRA 像素, 布局 B,G,R,A 每像素4字节, stride=width*4, top-down
//            生命周期: 调用期间必须保持有效, 函数返回后立即失效
// width/height: 屏幕图宽高
// templateData/templateLen: 模板图 PNG/JPG 字节（仍走 imdecode）
FINDIMAGE_API int FindImageOneFromBGRA(
        const unsigned char* bgraData, int width, int height,
        const unsigned char* templateData, int templateLen,
        double* threshold,
        int method,
        int* resultX,
        int* resultY,
        double* matchScore
);

// ===== 多目标模板匹配（BGRA 像素直查版本）=====
FINDIMAGE_API int FindImageMultiFromBGRA(
        const unsigned char* bgraData, int width, int height,
        const unsigned char* templateData, int templateLen,
        double* threshold,
        int method,
        MatchResult* results,
        int maxResults,
        int* actualCount
);


// ===== 单目标模板匹配（内存字节版本） =====
// screenData/screenLen:     屏幕图字节 (PNG/JPG 等格式编码后的字节数据)
// templateData/templateLen: 模板图字节
// 其他参数同 FindImageOne
FINDIMAGE_API int FindImageOneFromMemory(
    const unsigned char* screenData, int screenLen,
    const unsigned char* templateData, int templateLen,
    double* threshold,
    int method,
    int* resultX,
    int* resultY,
    double* matchScore
);

// ===== 多目标模板匹配（内存字节版本） =====
FINDIMAGE_API int FindImageMultiFromMemory(
    const unsigned char* screenData, int screenLen,
    const unsigned char* templateData, int templateLen,
    double* threshold,
    int method,
    MatchResult* results,
    int maxResults,
    int* actualCount
);

// ===== 区域颜色占比检测（用于进度条检测） =====
// 计算 图片指定矩形区域内，与目标颜色相近的像素占比。
// 用途：进度条填充比例检测、HP/MP 条检测、区域颜色统计等。
//
// imageData/imageLen: 图片字节 (PNG/JPG 等)
// regionX, regionY:   检测区域左上角坐标
// regionW, regionH:   检测区域宽高 (<=0 表示整张图)
// colorB, colorG, colorR: 目标颜色 (BGR 顺序，0-255)
// tolerance:          颜色容差 (0-255，建议 20-40，每通道独立比较)
// ratio:              [out] 填充比例 0.0 ~ 1.0
// 返回值: 1=成功, -1=错误(图片解码失败), -2=错误(区域越界)
FINDIMAGE_API int GetRegionColorRatio(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int colorB, int colorG, int colorR,
    int tolerance,
    double* ratio
);

// ===== 区域颜色占比检测（文件路径版本） =====
FINDIMAGE_API int GetRegionColorRatioFromFile(
    const char* imagePath,
    int regionX, int regionY, int regionW, int regionH,
    int colorB, int colorG, int colorR,
    int tolerance,
    double* ratio
);

// ===== 获取区域平均颜色 =====
// 用于检测某个区域的整体颜色（例如判断进度条是否变色）
// outB, outG, outR: [out] 平均颜色 BGR
FINDIMAGE_API int GetRegionMeanColor(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int* outB, int* outG, int* outR
);

// ===== 寻路相关 API =====

// ===== 颜色连通区域查找 =====
// 在图片指定区域内，找到与目标颜色相近的所有连通区域。
// 用途：在小地图上找玩家标记、目标点、NPC 标记等。
//
// imageData/imageLen: 图片字节 (PNG/JPG 等)
// regionX/Y/W/H:     检测区域 (<=0 表示整张图)
// colorB/G/R:        目标颜色 BGR
// tolerance:         颜色容差 (建议 20-40)
// minArea:           最小像素面积过滤 (小于此面积的区域被忽略，建议 5-50)
// blobs:             [out] 连通区域数组 (调用方分配)
// maxBlobs:          blobs 数组最大容量
// actualCount:       [out] 实际找到的区域数量
// 返回值: 1=成功, -1=错误(图片解码失败), -2=错误(区域越界)
FINDIMAGE_API int FindColorBlob(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int colorB, int colorG, int colorR,
    int tolerance, int minArea,
    ColorBlob* blobs, int maxBlobs, int* actualCount
);

// ===== 泛洪填充识别连续区域 =====
// 从起点 (startX, startY) 开始，识别所有与目标颜色相近且连通的像素区域。
// 用途：识别连续的可通行区域、识别同一颜色的连通地块。
//
// imageData/imageLen: 图片字节
// startX, startY:     起点 (必在区域内)
// colorB/G/R:        目标颜色 BGR
// tolerance:         颜色容差
// outArea:           [out] 区域像素总数
// outBoundX/Y/W/H:   [out] 区域边界框
// 返回值: 1=成功, -1=错误(图片解码失败), -2=错误(起点越界), -3=错误(起点颜色不匹配)
FINDIMAGE_API int FloodFillRegion(
    const unsigned char* imageData, int imageLen,
    int startX, int startY,
    int colorB, int colorG, int colorR,
    int tolerance,
    int* outArea,
    int* outBoundX, int* outBoundY, int* outBoundW, int* outBoundH
);

// ===== 构建网格地图 (A* 寻路用) =====
// 将图片指定区域按 tileSize 切分成网格，每个格子根据可通行颜色占比标记 0/1。
// 用途：A* 寻路、Dijkstra 寻路、网格化地图分析。
//
// imageData/imageLen:    图片字节
// regionX/Y/W/H:        待网格化的区域 (<=0 表示整张图)
// walkableB/G/R:        可通行颜色 BGR (如小地图的路面色)
// tolerance:            颜色容差
// tileSize:             每个格子的像素边长 (建议 8-32)
// walkableThreshold:    [in] 格子内可通行像素占比阈值 (0.0~1.0，>= 此值标记为可通行)
// gridMap:              [out] 网格地图数组 (调用方分配，0=障碍 1=可通行)
// gridMapSize:          gridMap 缓冲区大小 (字节数)
// gridW, gridH:         [out] 网格的列数和行数
// 返回值: 1=成功, -1=错误(图片解码失败), -2=错误(区域越界), -3=错误(缓冲区不足)
FINDIMAGE_API int BuildGridMap(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int walkableB, int walkableG, int walkableR,
    int tolerance, int tileSize,
    double* walkableThreshold,
    unsigned char* gridMap, int gridMapSize,
    int* gridW, int* gridH
);

// ===== Canny 边缘检测 + 轮廓提取 =====
// 在图片指定区域内进行 Canny 边缘检测，提取轮廓并返回每个轮廓的信息。
// 用途：障碍物边界识别、地图结构分析。
//
// imageData/imageLen:      图片字节
// regionX/Y/W/H:          检测区域 (<=0 表示整张图)
// lowThreshold:           [in] Canny 低阈值 (建议 50-100)
// highThreshold:          [in] Canny 高阈值 (建议 100-200，通常为低阈值的 2-3 倍)
// minArea:                最小轮廓面积过滤 (小于此面积的轮廓被忽略)
// contours:               [out] 轮廓信息数组 (调用方分配)
// maxContours:            contours 数组最大容量
// actualCount:            [out] 实际找到的轮廓数量
// 返回值: 1=成功, -1=错误(图片解码失败), -2=错误(区域越界)
FINDIMAGE_API int EdgeDetect(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    double* lowThreshold, double* highThreshold,
    int minArea,
    ContourInfo* contours, int maxContours, int* actualCount
);

// ===== 朝向检测 API =====
// 用于游戏角色朝向角度识别：找箭头/指针的朝向

// ===== 按颜色范围提取轮廓的旋转矩形 =====
// 在图片指定区域内，用 inRange 提取指定颜色范围的像素，
// 然后 findContours 找轮廓，最后 minAreaRect 求旋转矩形（含角度）。
//
// 用途：识别游戏角色箭头/罗盘指针/技能指示器的朝向角度
//
// imageData/imageLen:    图片字节
// regionX/Y/W/H:        检测区域 (<=0 表示整张图)
// colorB/G/R:           目标颜色 BGR (箭头/指针颜色)
// tolerance:            颜色容差 (0-255，每通道独立比较，建议 20-40)
// minArea:              最小轮廓面积过滤 (小于此面积的轮廓被忽略)
// rects:                [out] 旋转矩形数组 (调用方分配)
// maxRects:             rects 数组最大容量
// actualCount:          [out] 实际找到的数量
// 返回值: 1=成功, -1=错误(图片解码失败), -2=错误(区域越界)
FINDIMAGE_API int FindColorDirection(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int colorB, int colorG, int colorR,
    int tolerance, int minArea,
    RotatedRectInfo* rects, int maxRects, int* actualCount
);

// ===== 按双颜色范围提取轮廓的旋转矩形 =====
// 与 FindColorDirection 类似，但支持两个颜色范围（用 inRange 的 low/high 模式）。
// 适用于箭头颜色渐变、或需要同时匹配两种相近颜色的情况。
//
// colorLowB/G/R:    颜色下界 BGR
// colorHighB/G/R:   颜色上界 BGR
// 其他参数同 FindColorDirection
FINDIMAGE_API int FindColorDirectionRange(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int colorLowB, int colorLowG, int colorLowR,
    int colorHighB, int colorHighG, int colorHighR,
    int minArea,
    RotatedRectInfo* rects, int maxRects, int* actualCount
);

// ===== 获取最大颜色区域的朝向角度（简化版） =====
// 在指定区域内找指定颜色，返回面积最大的那个轮廓的旋转角度。
// 适用于只有一个箭头/指针的场景（最常见）。
//
// outAngle:    [out] OpenCV 4.x 旋转角度 (0 ~ 90)
//              朝向换算 (Go 端 DirectionFromRect 已自动处理):
//              width >= height: direction = angle
//              width <  height: direction = angle - 90
//              归一化到 [0, 360): 0°=右, 90°=下, 180°=左, 270°=上
// outCenterX/Y: [out] 箭头中心坐标
// outW/H:      [out] 旋转矩形的宽高 (OpenCV size.width / size.height)
// 返回值: 1=成功, 0=未找到, -1=错误
FINDIMAGE_API int GetDirectionAngle(
    const unsigned char* imageData, int imageLen,
    int regionX, int regionY, int regionW, int regionH,
    int colorB, int colorG, int colorR,
    int tolerance, int minArea,
    float* outAngle,
    float* outCenterX, float* outCenterY,
    float* outW, float* outH
);

// ===== 运动检测 =====
// 对比前后两帧，检测画面中的运动区域。
// 用途：检测怪物出现、技能弹道、场景变化等。
//
// prevFrame/prevLen: 前一帧图片字节 (PNG/JPG 等)
// currFrame/currLen: 当前帧图片字节
// threshold:        差异阈值 (建议 25-50，像素灰度差超过此值视为运动)
// minArea:          最小运动面积过滤 (小于此面积的区域被忽略)
// outXs/Ys/Ws/Hs:   [out] 运动区域矩形数组 (调用方分配)
// maxRects:         最多返回的矩形数
// actualCount:      [out] 实际返回的运动区域数量
// 返回值: >=0 成功（返回运动区域数量），<0 失败
FINDIMAGE_API int DetectMotion(
    const unsigned char* prevFrame, int prevLen,
    const unsigned char* currFrame, int currLen,
    double threshold,
    int minArea,
    int* outXs, int* outYs, int* outWs, int* outHs,
    int maxRects,
    int* actualCount
);

// ===== 地图拼接 =====
// 将多张小地图截图拼接为一张完整大地图。
// 用途：自动探索时拼接小地图为全景地图。
//
// images:        图片字节数组的指针数组
// imageLens:     每张图片的长度
// imageCount:    图片数量
// outPixels:     [out] 输出拼接后的 PNG 字节 (内部 new 分配，调用 FreeStitchResult 释放)
// outLen:        [out] 输出字节数
// outWidth/outHeight: [out] 输出宽高
// 返回值: 0=成功, -1=图片解码失败, -2=拼接失败(无重叠区域)
FINDIMAGE_API int StitchMap(
    const unsigned char** images,
    int* imageLens,
    int imageCount,
    unsigned char** outPixels,
    int* outLen,
    int* outWidth, int* outHeight
);

// 释放 StitchMap 的输出内存
FINDIMAGE_API void FreeStitchResult(unsigned char* pixels);

// ===== A* 寻路 =====
// 在 BuildGridMap 输出的网格地图上计算最短路径。
// 用途：地图上两点之间自动寻路，标点导航的核心。
//
// grid:          BuildGridMap 输出的网格 (0=障碍, 1=可通行)
// gridW/gridH:   网格宽高
// startX/Y:      起点（网格坐标）
// endX/Y:        终点（网格坐标）
// outPathX/Y:    [out] 路径点数组（含起终点，调用方分配）
// maxPathLen:    最大路径点数
// allowDiagonal: 0=四方向移动, 1=八方向移动
// 返回值: 路径点数(>=1), 0=无路径, <0=失败
FINDIMAGE_API int FindPath(
    const unsigned char* grid,
    int gridW, int gridH,
    int startX, int startY,
    int endX, int endY,
    int* outPathX, int* outPathY,
    int maxPathLen,
    int allowDiagonal
);

// ===== 多尺度模板匹配 =====
// 在不同缩放比例下匹配模板，解决同一图标在不同分辨率/缩放下的识别问题。
// 用途：不同大小的血条、技能图标等。
//
// screenBytes/screenLen:     屏幕图字节
// templateBytes/templateLen: 模板图字节
// threshold:                 匹配阈值 (0.0 ~ 1.0)
// method:                    匹配方法 (0=TM_CCOEFF_NORMED, 1=TM_CCORR_NORMED, 2=TM_SQDIFF_NORMED)
// scaleMin/scaleMax:         缩放范围 (相对于模板原始尺寸，如 0.5 ~ 2.0)
// scaleStep:                 缩放步长 (如 0.1，越小越精确但越慢)
// outX/outY:                 [out] 匹配中心点坐标
// outScore:                  [out] 匹配得分
// outScale:                  [out] 匹配时的缩放比例
// 返回值: 0=找到, -1=未找到, <-1=失败
FINDIMAGE_API int FindImageMultiScale(
    const unsigned char* screenBytes, int screenLen,
    const unsigned char* templateBytes, int templateLen,
    double threshold,
    int method,
    double scaleMin, double scaleMax, double scaleStep,
    int* outX, int* outY,
    double* outScore,
    double* outScale
);

// ===== 直方图比较 =====
// 比较两张图片的整体相似度。
// 用途：判断加载界面是否结束、场景是否切换等。
//
// imageA/lenA:  图片A字节
// imageB/lenB:  图片B字节
// method:       比较方法:
//                 0=HISTCMP_CORREL (越接近1越相似)
//                 1=HISTCMP_CHISQR (越接近0越相似)
//                 2=HISTCMP_INTERSECT (越接近1越相似)
//                 3=HISTCMP_BHATTACHARYYA (越接近0越相似)
// outSimilarity: [out] 相似度值
// 返回值: 0=成功, <0=失败
FINDIMAGE_API int CompareHistogram(
    const unsigned char* imageA, int lenA,
    const unsigned char* imageB, int lenB,
    int method,
    double* outSimilarity
);

// 获取最后一次错误的详细信息
FINDIMAGE_API const char* FindImageGetLastError();

// 获取DLL版本号
FINDIMAGE_API const char* FindImageGetVersion();

#ifdef __cplusplus
}
#endif

#endif // OPENCV_FINDIMAGE_H
