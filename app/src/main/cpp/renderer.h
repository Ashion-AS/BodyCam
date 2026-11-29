#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/native_window.h>
#include <jni.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

/**
 * 单线程 OpenGL 渲染器。
 *
 * 数据流：
 *   Camera2 ──SurfaceTexture──> OES 纹理 ──┐
 *                                          ├─ GL 合成（相机 + 水印）─┬─> 预览 SurfaceView
 *   水印 Bitmap ──RGBA 纹理 ───────────────┘                        └─> MediaRecorder 输入 Surface
 *
 * 设计约定：
 * 1. 所有 EGL / GL 调用只发生在渲染线程，其他线程通过命令队列投递；
 * 2. 跨线程不传 Java 对象——JNI 层先把 Surface 转成 ANativeWindow、
 *    把 Bitmap 拷成像素数组，再交给这里，避免 AttachCurrentThread 的坑；
 * 3. 需要同步结果的接口用 postAndWait，最长等 5 秒，避免死锁。
 */
class GlRenderer {
public:
    GlRenderer(JavaVM* vm, int videoWidth, int videoHeight);
    ~GlRenderer();

    bool start();
    void release();

    /** 摄像头输出用的 OES 纹理名（在 start() 成功后有效） */
    int cameraTexture() const { return cameraTexId_.load(); }

    /**
     * 当前总变换（SurfaceTexture 自带矩阵 × 校准旋转）下画面是竖幅还是横幅。
     * 不同机型的变换矩阵可能自带一次 90° 旋转，写死横/竖屏会压扁。
     */
    bool uprightPortrait() const { return uprightPortrait_.load(); }

    /** 绑定 SurfaceTexture 的全局引用（所有权转移给渲染器）；失败时调用方负责释放 */
    bool attachSurfaceTexture(jobject surfaceTextureGlobalRef);

    /** 预览窗口（所有权转移；传 nullptr 表示销毁）；失败时调用方负责释放 */
    bool setPreviewWindow(ANativeWindow* window, int viewWidth, int viewHeight);
    void updatePreviewSize(int viewWidth, int viewHeight);
    void setPreviewVisible(bool visible);

    void setVideoSize(int width, int height);

    /** 编码器输入窗口（所有权转移）；失败时调用方负责释放 */
    bool setEncoderWindow(ANativeWindow* window);
    void clearEncoderWindow();

    /** 开关「是否往编码器画帧」 */
    void setRecording(bool recording);

    /**
     * 预录缓存编码器窗口（所有权转移）；传 nullptr 表示销毁。
     * 与正式录像编码器互斥：预录开启时往这里画，录像开始时预录先停。
     */
    void setPreRecordWindow(ANativeWindow* window);

    /**
     * 预录交接：把当前预录窗口**原地**升级成正式录像的编码目标。
     *
     * 不销毁也不重建 EGLSurface —— 中间只要出现「没有编码窗口」的一瞬，
     * 渲染线程那几帧就不会往编码器画，成片里便是几百毫秒的空洞。
     * 调用后 `recording_` 变为 true，预录窗口随即失效。
     *
     * @return false = 当前没有挂预录窗口（调用方应退回 setPreRecordWindow(null)
     *         + setEncoderWindow() 的老路径）
     */
    bool promotePreRecordToEncoder();

    /**
     * 底部操作坞的液态玻璃按钮（屏幕像素坐标，左上角原点）。
     *
     * 只在预览通道里画：它采样的就是画面上那层相机图像，烧进录像没有意义
     * （录像画面里不该出现按钮）。绘制发生在预览 drawScene 之后、swap 之前。
     */
    struct GlassButton {
        float cx = 0.f;
        float cy = 0.f;
        float r = 0.f;
        /** 0 = 玻璃，1 = 红实心（录像键），2 = 录像中（深底 + 红环） */
        int style = 0;
    };

    /** 由 Java 层在布局/状态变化时调用；线程安全，渲染线程下一帧生效 */
    void setGlassButtons(const float* data, int count);

    /** 玻璃层是否真的可用（片元着色器编不出来时为 false，调用方退回 XML 底） */
    bool glassSupported() const { return glassProgram_ != 0; }

    /**
     * 更新某一块水印：像素为 RGBA_8888 预乘 alpha。
     *
     * @param slot 水印槽号（0~3），四角各一块；同一槽重复调用即覆盖。
     * @param leftFrac/bottomFrac 该块左下角相对画面的位置（0~1）
     * @param widthFrac 该块宽度占画面宽度的比例
     * @param anchorLeft true = 按 leftFrac 从左边对齐，false = 按 leftFrac 作为
     *                   右边界对齐（用于右上/右下角）
     * @param anchorBottom true = 按 bottomFrac 从底边对齐，false = 按 bottomFrac
     *                   作为上边界对齐（用于左上/右上角）
     */
    void setWatermarkPixels(int slot, std::vector<uint8_t> pixels, int width, int height,
                            float leftFrac, float bottomFrac, float widthFrac,
                            bool anchorLeft, bool anchorBottom);

    /** 清空某一块水印（该角没有内容时调用） */
    void clearWatermark(int slot);

    /**
     * 画面方向（度，0/90/180/270）。
     * 只在**纹理坐标**上旋转，几何始终铺满整个视口，
     * 所以旋转后不会因为视口长宽比不同而被拉伸变形。
     */
    void setRotation(float degrees);

    /** 相机新帧到达（SurfaceTexture.OnFrameAvailableListener 里调用） */
    void onFrameAvailable();

private:
    void threadMain();
    bool initEgl();
    void destroyEgl();
    bool makeCurrent(EGLSurface surface);
    bool buildPrograms();
    GLuint compileShader(GLenum type, const char* source);
    void updateCameraTexture();
    void uploadWatermarkIfNeeded();
    void renderFrame();
    void drawScene(int targetWidth, int targetHeight, bool fitInside, bool withWatermark);

    void drawGlassButtons(int targetWidth, int targetHeight);


    void post(std::function<void()> fn);
    bool postAndWait(const std::function<void()>& fn);

    JavaVM* vm_;
    int videoW_;
    int videoH_;

    // ---- EGL ----
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLConfig config_ = nullptr;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface pbuffer_ = EGL_NO_SURFACE;
    EGLSurface previewSurface_ = EGL_NO_SURFACE;
    EGLSurface encoderSurface_ = EGL_NO_SURFACE;
    EGLSurface preRecordSurface_ = EGL_NO_SURFACE;
    ANativeWindow* previewWindow_ = nullptr;
    ANativeWindow* encoderWindow_ = nullptr;
    ANativeWindow* preRecordWindow_ = nullptr;
    int previewW_ = 0;
    int previewH_ = 0;

    // ---- GL ----
    GLuint cameraTex_ = 0;
    std::atomic<int> cameraTexId_{0};
    GLuint cameraProgram_ = 0;
    GLuint watermarkProgram_ = 0;
    GLuint glassProgram_ = 0;

    // 玻璃按钮：Java 层写入、渲染线程读取，用一把小锁保护
    std::mutex glassLock_;
    std::vector<GlassButton> glassButtons_;
    /** drawScene 最近一次用的视口与相机纹理矩阵，玻璃通道按同一套映射采样 */
    int vpX_ = 0;
    int vpY_ = 0;
    int vpW_ = 0;
    int vpH_ = 0;
    float lastTexM_[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    GLint glassMatrixLoc_ = -1;
    GLint glassSamplerLoc_ = -1;
    GLint glassTexMatrixLoc_ = -1;
    GLint glassTexOriginLoc_ = -1;
    GLint glassTexScaleLoc_ = -1;
    GLint glassPxToUVLoc_ = -1;
    GLint glassFillLoc_ = -1;
    GLint glassRimLoc_ = -1;

    GLint camPosLoc_ = -1;
    GLint camTexLoc_ = -1;
    GLint camMatrixLoc_ = -1;
    GLint camSamplerLoc_ = -1;
    GLint camTexMatrixLoc_ = -1;

    GLint wmPosLoc_ = -1;
    GLint wmTexLoc_ = -1;
    GLint wmMatrixLoc_ = -1;
    GLint wmSamplerLoc_ = -1;

    GLuint wmTex_ = 0;
    int wmTexW_ = 0;
    int wmTexH_ = 0;

    /**
     * 四角水印槽，各自独立的纹理与位置。
     *
     * 用固定 4 个槽而不是动态容器：角数本来就是固定的（左上/右上/左下/右下），
     * 槽号直接由 Java 侧枚举映射过来，省掉查找与内存分配。
     */
    static constexpr int WM_SLOTS = 4;

    struct WatermarkSlot {
        GLuint tex = 0;
        int texW = 0;
        int texH = 0;
        float leftFrac = 0.0f;
        float bottomFrac = 0.0f;
        float widthFrac = 0.4f;
        bool anchorLeft = true;
        bool anchorBottom = true;
        bool present = false;
    };
    WatermarkSlot wmSlots_[WM_SLOTS];

    /** 待上传的位图（主线程写入，渲染线程消费），与槽一一对应 */
    struct PendingWatermark {
        std::vector<uint8_t> pixels;
        int width = 0;
        int height = 0;
        float leftFrac = 0.0f;
        float bottomFrac = 0.0f;
        float widthFrac = 0.4f;
        bool anchorLeft = true;
        bool anchorBottom = true;
        bool present = false;
        bool dirty = false;
    };
    std::mutex wmMutex_;
    PendingWatermark wmPending_[WM_SLOTS];

    /** 画面旋转角度，0/90/180/270（作用在纹理坐标上） */
    float rotationDeg_ = 0.0f;

    /** 当前总变换下画面是否为竖幅（由 drawScene 每次绘制时更新） */
    std::atomic<bool> uprightPortrait_{false};

    // ---- SurfaceTexture ----
    jobject stObject_ = nullptr;
    jclass stClass_ = nullptr;
    jmethodID stUpdateTexImage_ = nullptr;
    jmethodID stGetTimestamp_ = nullptr;
    jmethodID stGetTransformMatrix_ = nullptr;
    jfloatArray texMatrixArray_ = nullptr;
    float texMatrix_[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    int64_t lastTimestamp_ = 0;

    // ---- 线程与命令队列 ----
    std::thread thread_;
    std::mutex lock_;
    std::condition_variable cv_;
    std::condition_variable initCv_;
    std::deque<std::function<void()>> commands_;
    bool running_ = false;
    bool recording_ = false;
    bool previewVisible_ = true;
    bool framePending_ = false;
    bool initialized_ = false;
    std::atomic<bool> initOk_{false};
    int frameCounter_ = 0;

    JNIEnv* env_ = nullptr;  // 仅渲染线程使用
};
