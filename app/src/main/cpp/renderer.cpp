#include "renderer.h"
#include "shaders.h"

#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>

#define LOG_TAG "BodyCamGL"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif

const GLfloat kQuad[] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
const GLfloat kTexCoord[] = {0.f, 0.f, 1.f, 0.f, 0.f, 1.f, 1.f, 1.f};
// 位图第 0 行是图像顶部，而 GL 的 v=0 在底部，所以水印贴图要翻转 v
const GLfloat kTexCoordFlipY[] = {0.f, 1.f, 1.f, 1.f, 0.f, 0.f, 1.f, 0.f};

// 绝不能用于编码器时间戳：那是 steady_clock（CLOCK_MONOTONIC），
// 与相机帧的 CLOCK_BOOTTIME 不同源，混用会写出时间轴错乱的 PTS。
int64_t nowNanos() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

/** 列主序 4x4 矩阵相乘：out = a * b */
void multiply4(const float a[16], const float b[16], float out[16]) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.f;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + row] * b[col * 4 + k];
            out[col * 4 + row] = sum;
        }
    }
}

/**
 * 纹理坐标的旋转矩阵（绕 (0.5,0.5)）。
 *
 * 方向说明：相机 SurfaceTexture 的变换矩阵自带一次 Y 翻转，
 * 旋转是乘在它左边的，视觉方向会被这次翻转反号。
 * 所以这里「逻辑 90（顺时针）」在 UV 空间要写成逆时针的采样式，
 * 屏幕上看才是顺时针，才能和系统相机 / 我们自己的 JPEG 输出对齐。
 *
 *   逻辑 90  -> (u,v) -> (v, 1-u)
 *   逻辑 180 -> (u,v) -> (1-u, 1-v)
 *   逻辑 270 -> (u,v) -> (1-v, u)
 *
 * 几何顶点始终铺满视口，所以旋转后不会因为视口长宽比不同而被拉扁。
 */
void rotationMatrix2d(float deg, float m[16]) {
    for (int i = 0; i < 16; ++i) m[i] = 0.f;
    m[0] = m[5] = m[10] = m[15] = 1.f;

    int d = static_cast<int>(deg) % 360;
    if (d < 0) d += 360;

    if (d == 90) {
        m[0] = 0.f;  m[1] = -1.f;  // col0
        m[4] = 1.f;  m[5] = 0.f;   // col1
        m[12] = 0.f; m[13] = 1.f;  // col3
    } else if (d == 180) {
        m[0] = -1.f; m[5] = -1.f;
        m[12] = 1.f; m[13] = 1.f;
    } else if (d == 270) {
        m[0] = 0.f;  m[1] = 1.f;
        m[4] = -1.f; m[5] = 0.f;
        m[12] = 1.f; m[13] = 0.f;
    }
}

}  // namespace

GlRenderer::GlRenderer(JavaVM* vm, int videoWidth, int videoHeight)
    : vm_(vm), videoW_(videoWidth), videoH_(videoHeight) {}

GlRenderer::~GlRenderer() { release(); }

// ---------------------------------------------------------------- 生命周期

bool GlRenderer::start() {
    {
        std::lock_guard<std::mutex> lk(lock_);
        if (running_) return initOk_.load();
        running_ = true;
    }
    thread_ = std::thread(&GlRenderer::threadMain, this);

    std::unique_lock<std::mutex> lk(lock_);
    initCv_.wait_for(lk, std::chrono::seconds(10), [this] { return initialized_; });
    return initOk_.load();
}

void GlRenderer::release() {
    {
        std::lock_guard<std::mutex> lk(lock_);
        if (!running_) return;
        running_ = false;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void GlRenderer::threadMain() {
    JNIEnv* env = nullptr;
    if (vm_->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        LOGE("AttachCurrentThread failed");
        std::lock_guard<std::mutex> lk(lock_);
        initialized_ = true;
        initOk_ = false;
        initCv_.notify_all();
        return;
    }
    env_ = env;

    const bool ok = initEgl() && buildPrograms();
    if (ok) {
        glGenTextures(1, &cameraTex_);
        cameraTexId_.store(static_cast<int>(cameraTex_));
        LOGI("GL ready, video=%dx%d texture=%u", videoW_, videoH_, cameraTex_);
    } else {
        LOGE("GL init failed");
    }

    {
        std::lock_guard<std::mutex> lk(lock_);
        initialized_ = true;
        initOk_ = ok;
    }
    initCv_.notify_all();

    if (!ok) {
        vm_->DetachCurrentThread();
        return;
    }

    while (true) {
        std::deque<std::function<void()>> commands;
        bool frame = false;
        {
            std::unique_lock<std::mutex> lk(lock_);
            cv_.wait_for(lk, std::chrono::milliseconds(100),
                         [this] { return !running_ || !commands_.empty() || framePending_; });
            if (!running_) break;
            frame = framePending_;
            framePending_ = false;
            commands.swap(commands_);
        }
        for (auto& c : commands) c();
        if (frame) renderFrame();
    }

    // 收尾：上下文还在，先删 GL 资源
    for (auto& s : wmSlots_) {
        if (s.tex) glDeleteTextures(1, &s.tex);
    }
    if (cameraTex_) glDeleteTextures(1, &cameraTex_);
    if (cameraProgram_) glDeleteProgram(cameraProgram_);
    if (watermarkProgram_) glDeleteProgram(watermarkProgram_);
    if (texMatrixArray_ && env_) {
        env_->DeleteGlobalRef(texMatrixArray_);
        texMatrixArray_ = nullptr;
    }
    if (stClass_ && env_) {
        env_->DeleteGlobalRef(stClass_);
        stClass_ = nullptr;
    }
    if (stObject_ && env_) {
        env_->DeleteGlobalRef(stObject_);
        stObject_ = nullptr;
    }
    destroyEgl();
    env_ = nullptr;
    vm_->DetachCurrentThread();
}

// ---------------------------------------------------------------- EGL

bool GlRenderer::initEgl() {
    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY) {
        LOGE("eglGetDisplay failed");
        return false;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(display_, &major, &minor)) {
        LOGE("eglInitialize failed");
        display_ = EGL_NO_DISPLAY;
        return false;
    }
    LOGI("EGL %d.%d", major, minor);
    eglBindAPI(EGL_OPENGL_ES_API);

    struct Attempt {
        EGLint surfaceType;
        bool recordable;
    };
    // 优先要 RECORDABLE（给 MediaRecorder 用），不行再逐级退让
    const Attempt attempts[] = {
            {EGL_WINDOW_BIT | EGL_PBUFFER_BIT, true},
            {EGL_WINDOW_BIT | EGL_PBUFFER_BIT, false},
            {EGL_WINDOW_BIT, true},
            {EGL_WINDOW_BIT, false},
    };

    for (const auto& a : attempts) {
        EGLint attrs[32];
        int i = 0;
        attrs[i++] = EGL_RENDERABLE_TYPE;
        attrs[i++] = EGL_OPENGL_ES2_BIT;
        attrs[i++] = EGL_SURFACE_TYPE;
        attrs[i++] = a.surfaceType;
        attrs[i++] = EGL_RED_SIZE;
        attrs[i++] = 8;
        attrs[i++] = EGL_GREEN_SIZE;
        attrs[i++] = 8;
        attrs[i++] = EGL_BLUE_SIZE;
        attrs[i++] = 8;
        attrs[i++] = EGL_ALPHA_SIZE;
        attrs[i++] = 8;
        if (a.recordable) {
            attrs[i++] = EGL_RECORDABLE_ANDROID;
            attrs[i++] = 1;
        }
        attrs[i++] = EGL_NONE;

        EGLint count = 0;
        config_ = nullptr;
        if (eglChooseConfig(display_, attrs, &config_, 1, &count) && count > 0 && config_) {
            LOGI("EGLConfig selected (recordable=%d)", a.recordable ? 1 : 0);
            break;
        }
    }
    if (!config_) {
        LOGE("eglChooseConfig failed");
        return false;
    }

    const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, ctxAttrs);
    if (context_ == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed 0x%x", eglGetError());
        return false;
    }

    const EGLint pbAttrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    pbuffer_ = eglCreatePbufferSurface(display_, config_, pbAttrs);
    if (pbuffer_ == EGL_NO_SURFACE || !makeCurrent(pbuffer_)) {
        if (!eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_)) {
            LOGE("eglMakeCurrent failed 0x%x", eglGetError());
            return false;
        }
    }
    return true;
}

void GlRenderer::destroyEgl() {
    if (display_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (previewSurface_ != EGL_NO_SURFACE) eglDestroySurface(display_, previewSurface_);
        if (encoderSurface_ != EGL_NO_SURFACE) eglDestroySurface(display_, encoderSurface_);
        if (preRecordSurface_ != EGL_NO_SURFACE) eglDestroySurface(display_, preRecordSurface_);
        if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
        if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
        eglTerminate(display_);
    }
    if (previewWindow_) {
        ANativeWindow_release(previewWindow_);
        previewWindow_ = nullptr;
    }
    if (encoderWindow_) {
        ANativeWindow_release(encoderWindow_);
        encoderWindow_ = nullptr;
    }
    if (preRecordWindow_) {
        ANativeWindow_release(preRecordWindow_);
        preRecordWindow_ = nullptr;
    }
    previewSurface_ = EGL_NO_SURFACE;
    encoderSurface_ = EGL_NO_SURFACE;
    preRecordSurface_ = EGL_NO_SURFACE;
    pbuffer_ = EGL_NO_SURFACE;
    context_ = EGL_NO_CONTEXT;
    display_ = EGL_NO_DISPLAY;
}

bool GlRenderer::makeCurrent(EGLSurface surface) {
    if (display_ == EGL_NO_DISPLAY || context_ == EGL_NO_CONTEXT) return false;
    if (surface == EGL_NO_SURFACE) {
        if (pbuffer_ == EGL_NO_SURFACE) {
            return eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) == EGL_TRUE;
        }
        surface = pbuffer_;
    }
    return eglMakeCurrent(display_, surface, surface, context_) == EGL_TRUE;
}

// ---------------------------------------------------------------- 着色器

GLuint GlRenderer::compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        GLint len = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
        std::vector<char> log(len > 1 ? len : 1);
        glGetShaderInfoLog(shader, len, nullptr, log.data());
        LOGE("shader compile failed: %s", log.data());
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool GlRenderer::buildPrograms() {
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint camFs = compileShader(GL_FRAGMENT_SHADER, kCameraFragment);
    GLuint wmFs = compileShader(GL_FRAGMENT_SHADER, kWatermarkFragment);
    // 玻璃按钮的片元着色器依赖 OES 扩展；老驱动编不过就退化成没有玻璃层，
    // 不能因此让整个渲染器起不来（预览优先）
    GLuint glassFs = compileShader(GL_FRAGMENT_SHADER, kGlassFragment);
    if (!vs || !camFs || !wmFs) return false;

    auto link = [&](GLuint fs) -> GLuint {
        GLuint program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            GLint len = 0;
            glGetProgramiv(program, GL_INFO_LOG_LENGTH, &len);
            std::vector<char> log(len > 1 ? len : 1);
            glGetProgramInfoLog(program, len, nullptr, log.data());
            LOGE("program link failed: %s", log.data());
            glDeleteProgram(program);
            return 0;
        }
        return program;
    };

    cameraProgram_ = link(camFs);
    watermarkProgram_ = link(wmFs);
    if (glassFs) glassProgram_ = link(glassFs);
    glDeleteShader(vs);
    glDeleteShader(camFs);
    glDeleteShader(wmFs);
    if (glassFs) glDeleteShader(glassFs);
    if (!cameraProgram_ || !watermarkProgram_) return false;
    if (!glassProgram_) {
        // 玻璃层可选：编不出来只丢这个效果，预览照常
        LOGW("glass shader unavailable, dock buttons fall back");
    }

    camPosLoc_ = glGetAttribLocation(cameraProgram_, "aPos");
    camTexLoc_ = glGetAttribLocation(cameraProgram_, "aTex");
    camMatrixLoc_ = glGetUniformLocation(cameraProgram_, "uMatrix");
    camSamplerLoc_ = glGetUniformLocation(cameraProgram_, "sTex");
    camTexMatrixLoc_ = glGetUniformLocation(cameraProgram_, "uTexMatrix");

    if (glassProgram_) {
        glassMatrixLoc_ = glGetUniformLocation(glassProgram_, "uMatrix");
        glassSamplerLoc_ = glGetUniformLocation(glassProgram_, "sTex");
        glassTexMatrixLoc_ = glGetUniformLocation(glassProgram_, "uTexMatrix");
        glassTexOriginLoc_ = glGetUniformLocation(glassProgram_, "uTexOrigin");
        glassTexScaleLoc_ = glGetUniformLocation(glassProgram_, "uTexScale");
        glassPxToUVLoc_ = glGetUniformLocation(glassProgram_, "uPxToUV");
        glassFillLoc_ = glGetUniformLocation(glassProgram_, "uFill");
        glassRimLoc_ = glGetUniformLocation(glassProgram_, "uRim");
    }
    wmPosLoc_ = glGetAttribLocation(watermarkProgram_, "aPos");
    wmTexLoc_ = glGetAttribLocation(watermarkProgram_, "aTex");
    wmMatrixLoc_ = glGetUniformLocation(watermarkProgram_, "uMatrix");
    wmSamplerLoc_ = glGetUniformLocation(watermarkProgram_, "sTex");
    jfloatArray local = env_->NewFloatArray(16);
    if (!local) return false;
    texMatrixArray_ = static_cast<jfloatArray>(env_->NewGlobalRef(local));
    env_->DeleteLocalRef(local);
    return texMatrixArray_ != nullptr;
}

// ---------------------------------------------------------------- SurfaceTexture

bool GlRenderer::attachSurfaceTexture(jobject surfaceTextureGlobalRef) {
    if (!surfaceTextureGlobalRef) return false;
    return postAndWait([this, surfaceTextureGlobalRef]() {
        if (stClass_) {
            env_->DeleteGlobalRef(stClass_);
            stClass_ = nullptr;
        }
        if (stObject_) {
            env_->DeleteGlobalRef(stObject_);
        }
        stObject_ = surfaceTextureGlobalRef;
        stClass_ = static_cast<jclass>(env_->NewGlobalRef(env_->GetObjectClass(stObject_)));
        stUpdateTexImage_ = env_->GetMethodID(stClass_, "updateTexImage", "()V");
        stGetTimestamp_ = env_->GetMethodID(stClass_, "getTimestamp", "()J");
        stGetTransformMatrix_ = env_->GetMethodID(stClass_, "getTransformMatrix", "([F)V");
        LOGI("SurfaceTexture attached");
    });
}

void GlRenderer::updateCameraTexture() {
    if (!stObject_ || !env_ || !stUpdateTexImage_) return;
    env_->CallVoidMethod(stObject_, stUpdateTexImage_);
    if (env_->ExceptionCheck()) {
        env_->ExceptionClear();
        return;
    }
    lastTimestamp_ = env_->CallLongMethod(stObject_, stGetTimestamp_);
    if (stGetTransformMatrix_ && texMatrixArray_) {
        env_->CallVoidMethod(stObject_, stGetTransformMatrix_, texMatrixArray_);
        if (env_->ExceptionCheck()) {
            env_->ExceptionClear();
        } else {
            env_->GetFloatArrayRegion(texMatrixArray_, 0, 16, texMatrix_);
        }
    }
}

// ---------------------------------------------------------------- 水印

void GlRenderer::setWatermarkPixels(int slot, std::vector<uint8_t> pixels, int width, int height,
                                    float leftFrac, float bottomFrac, float widthFrac,
                                    bool anchorLeft, bool anchorBottom) {
    if (slot < 0 || slot >= WM_SLOTS) return;
    std::lock_guard<std::mutex> lk(wmMutex_);
    PendingWatermark& p = wmPending_[slot];
    p.pixels = std::move(pixels);
    p.width = width;
    p.height = height;
    p.leftFrac = leftFrac;
    p.bottomFrac = bottomFrac;
    p.widthFrac = widthFrac;
    p.anchorLeft = anchorLeft;
    p.anchorBottom = anchorBottom;
    p.present = true;
    p.dirty = true;
}

void GlRenderer::clearWatermark(int slot) {
    if (slot < 0 || slot >= WM_SLOTS) return;
    std::lock_guard<std::mutex> lk(wmMutex_);
    PendingWatermark& p = wmPending_[slot];
    p.pixels.clear();
    p.present = false;
    p.dirty = true;
}

void GlRenderer::setRotation(float degrees) {
    post([this, degrees]() { rotationDeg_ = degrees; });
}

void GlRenderer::uploadWatermarkIfNeeded() {
    for (int i = 0; i < WM_SLOTS; ++i) {
        std::vector<uint8_t> data;
        int w = 0, h = 0;
        bool present = false;
        float leftFrac = 0.0f, bottomFrac = 0.0f, widthFrac = 0.4f;
        bool anchorLeft = true, anchorBottom = true;
        {
            std::lock_guard<std::mutex> lk(wmMutex_);
            PendingWatermark& p = wmPending_[i];
            if (!p.dirty) continue;
            p.dirty = false;
            data.swap(p.pixels);
            w = p.width;
            h = p.height;
            present = p.present;
            leftFrac = p.leftFrac;
            bottomFrac = p.bottomFrac;
            widthFrac = p.widthFrac;
            anchorLeft = p.anchorLeft;
            anchorBottom = p.anchorBottom;
        }

        WatermarkSlot& s = wmSlots_[i];
        s.leftFrac = leftFrac;
        s.bottomFrac = bottomFrac;
        s.widthFrac = widthFrac;
        s.anchorLeft = anchorLeft;
        s.anchorBottom = anchorBottom;
        s.present = present && w > 0 && h > 0 && !data.empty();
        if (!s.present) continue;

        if (!s.tex) glGenTextures(1, &s.tex);
        glBindTexture(GL_TEXTURE_2D, s.tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data.data());
        s.texW = w;
        s.texH = h;
    }
}

// ---------------------------------------------------------------- 液态玻璃按钮

void GlRenderer::setGlassButtons(const float* data, int count) {
    std::vector<GlassButton> out;
    if (data && count > 0) {
        // 每个按钮 4 个 float：cx, cy, r, style
        const int n = count / 4;
        out.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; i++) {
            GlassButton b;
            b.cx = data[i * 4];
            b.cy = data[i * 4 + 1];
            b.r = data[i * 4 + 2];
            b.style = static_cast<int>(data[i * 4 + 3]);
            if (b.r > 0.f) out.push_back(b);
        }
    }
    std::lock_guard<std::mutex> lk(glassLock_);
    glassButtons_.swap(out);
}

void GlRenderer::drawGlassButtons(int targetWidth, int targetHeight) {
    if (!glassProgram_ || targetWidth <= 0 || targetHeight <= 0) return;
    if (vpW_ <= 0 || vpH_ <= 0) return;

    std::vector<GlassButton> buttons;
    {
        std::lock_guard<std::mutex> lk(glassLock_);
        buttons = glassButtons_;
    }
    if (buttons.empty()) return;

    const float W = static_cast<float>(targetWidth);
    const float H = static_cast<float>(targetHeight);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(glassProgram_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, cameraTex_);
    glUniform1i(glassSamplerLoc_, 0);
    glUniformMatrix4fv(glassTexMatrixLoc_, 1, GL_FALSE, lastTexM_);
    glEnableVertexAttribArray(camPosLoc_);
    glVertexAttribPointer(camPosLoc_, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(camTexLoc_);
    glVertexAttribPointer(camTexLoc_, 2, GL_FLOAT, GL_FALSE, 0, kTexCoord);

    for (const GlassButton& b : buttons) {
        const float size = b.r * 2.f;
        // 屏幕(左上原点, y 向下) → GL(左下原点, y 向上)
        const float glLeft = b.cx - b.r;
        const float glBottom = H - (b.cy + b.r);
        // 1 个表面像素对应的纹理坐标步长（预览四边形把视口映射到 0..1）
        const float pxU = 1.f / static_cast<float>(vpW_);
        const float pxV = 1.f / static_cast<float>(vpH_);
        // 这块方框在预览纹理坐标里的起点与跨度
        const float u0 = (glLeft - static_cast<float>(vpX_)) * pxU;
        const float v0 = (glBottom - static_cast<float>(vpY_)) * pxV;
        const float du = size * pxU;
        const float dv = size * pxV;

        // 顶点矩阵：单位四边形 [-1,1] → 这块方框的 NDC。
        //
        // 注意换算基准是**视口**不是表面尺寸：预览是 cover 铺满，视口
        // （vpW×vpH，实测 1710×3040）比表面（1440×3040）还宽、还带负偏移。
        // 按表面尺寸算会横向放大 1710/1440 倍——圆扣变椭圆，圆心还会整体左移，
        // 图标看起来就不居中了。
        //   一个 NDC 单位 = vpW/2 像素（横向）、vpH/2 像素（纵向）
        //   四边形跨度 2 → 直径 2r 像素需要缩放 2r/vpW（纵向同理）
        const float fw = static_cast<float>(vpW_);
        const float fh = static_cast<float>(vpH_);
        const float fx = static_cast<float>(vpX_);
        const float fy = static_cast<float>(vpY_);
        const float sx = 2.f * b.r / fw;
        const float sy = 2.f * b.r / fh;
        const float tx = 2.f * (glLeft + b.r - fx) / fw - 1.f;
        const float ty = 2.f * (glBottom + b.r - fy) / fh - 1.f;
        const GLfloat m[16] = {
                sx, 0, 0, 0,
                0, sy, 0, 0,
                0, 0, 1, 0,
                tx, ty, 0, 1
        };
        glUniformMatrix4fv(glassMatrixLoc_, 1, GL_FALSE, m);
        glUniform2f(glassTexOriginLoc_, u0, v0);
        glUniform2f(glassTexScaleLoc_, du, dv);
        glUniform2f(glassPxToUVLoc_, pxU, pxV);

        // 三种底色：玻璃 / 红实心 / 录像中（深底 + 红环）
        switch (b.style) {
            case 1:  // 录像键（未录）
                glUniform4f(glassFillLoc_, 0.776f, 0.157f, 0.157f, 0.86f);
                glUniform3f(glassRimLoc_, 1.f, 1.f, 1.f);
                break;
            case 2:  // 录像中：深底，外沿红色
                glUniform4f(glassFillLoc_, 0.024f, 0.031f, 0.043f, 0.72f);
                glUniform3f(glassRimLoc_, 1.f, 0.322f, 0.322f);
                break;
            default: // 普通玻璃
                glUniform4f(glassFillLoc_, 0.05f, 0.06f, 0.07f, 0.10f);
                glUniform3f(glassRimLoc_, 1.f, 1.f, 1.f);
                break;
        }
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    glDisableVertexAttribArray(camPosLoc_);
    glDisableVertexAttribArray(camTexLoc_);
    glDisable(GL_BLEND);
}

// ---------------------------------------------------------------- 绘制

void GlRenderer::renderFrame() {
    const bool hasPreview = previewVisible_ && previewSurface_ != EGL_NO_SURFACE;
    const bool hasEncoder = recording_ && encoderSurface_ != EGL_NO_SURFACE;
    // 预录缓存：只要有窗口就一直画（预录开启期间 recording_ 为 false）
    const bool hasPreRecord = !recording_ && preRecordSurface_ != EGL_NO_SURFACE;

    if (!hasPreview && !hasEncoder && !hasPreRecord) {
        // 关键：即使这一刻不画，也必须把相机帧消费掉（updateTexImage）。
        // 否则 SurfaceTexture 的缓冲队列会被几帧填满，相机拿不到空闲 buffer，
        // 之后就不再出帧了 —— 表现就是「切后台再回前台，预览黑屏」。
        if (makeCurrent(EGL_NO_SURFACE)) {
            updateCameraTexture();
        }
        return;
    }

    EGLSurface first = hasEncoder ? encoderSurface_
                                  : (hasPreRecord ? preRecordSurface_ : previewSurface_);
    if (!makeCurrent(first)) {
        LOGW("makeCurrent failed, drop frame");
        return;
    }

    updateCameraTexture();
    uploadWatermarkIfNeeded();

    // 编码器/预录的呈现时间戳必须和相机帧同源（CLOCK_BOOTTIME）。
    // 相机还没出帧时 lastTimestamp_ 为 0，绝不能回退到 nowNanos()（steady_clock），
    // 否则混进一个不同时基的 PTS，环形队列按它算窗口时会把正常帧全裁掉。
    const int64_t encTs = lastTimestamp_;

    // 先画编码器：它可能阻塞（等编码器消费），不能让它拖住预览
    if (hasEncoder && encTs > 0) {
        drawScene(videoW_, videoH_, false, true);
        eglPresentationTimeANDROID(display_, encoderSurface_, encTs);
        if (!eglSwapBuffers(display_, encoderSurface_)) {
            LOGW("encoder swap failed 0x%x", eglGetError());
        }
    }

    // 预录缓存编码器：同正式编码器一样画满整幅输出画幅
    if (hasPreRecord && encTs > 0) {
        drawScene(videoW_, videoH_, false, true);
        eglPresentationTimeANDROID(display_, preRecordSurface_, encTs);
        if (!eglSwapBuffers(display_, preRecordSurface_)) {
            LOGW("pre-record swap failed 0x%x", eglGetError());
        }
    }

    // 预览最后画并最后 swap，保证屏幕上看到的是最新一帧。
    // 注意：只要前面画过编码器/预录 surface，当前 context 就不是预览 surface，
    // 必须显式切回来，否则 eglSwapBuffers 会报 EGL_BAD_SURFACE(0x300d) 黑屏。
    if (hasPreview) {
        if (first != previewSurface_ && !makeCurrent(previewSurface_)) return;
        drawScene(previewW_, previewH_, true, false);
        // 操作坞的液态玻璃：采样刚画好的相机图像做折射，只在预览通道出现
        drawGlassButtons(previewW_, previewH_);
        if (!eglSwapBuffers(display_, previewSurface_)) {
            LOGW("preview swap failed 0x%x", eglGetError());
        }
    }


    if ((frameCounter_++ % 30) == 0) {
        LOGI("frame preview=%d enc=%d pre=%d visible=%d pSurf=%p eSurf=%p preSurf=%p",
             hasPreview ? 1 : 0, hasEncoder ? 1 : 0, hasPreRecord ? 1 : 0,
             previewVisible_ ? 1 : 0,
             reinterpret_cast<void*>(previewSurface_),
             reinterpret_cast<void*>(encoderSurface_),
             reinterpret_cast<void*>(preRecordSurface_));
    }
}

void GlRenderer::drawScene(int targetWidth, int targetHeight, bool fitInside,
                           bool withWatermark) {
    if (targetWidth <= 0 || targetHeight <= 0) return;

    int vpX = 0, vpY = 0, vpW = targetWidth, vpH = targetHeight;
    if (fitInside) {
        // 按画面实际横竖选缩放方式（用上一帧的结果，差一帧无感）：
        //   竖幅 —— cover，铺满屏幕，宁可裁掉一点边缘也不留黑边（与之前一致）；
        //   横幅 —— contain，等比缩放完整显示，屏幕与画面方向不一致时留黑边。
        // 有机型（MTK DSJ-D100）传感器上报 orientation=0、实际输出横向帧且变换矩阵
        // 不做预旋转，对它强行 cover 会把横向画面压进竖屏视口，这就是画面被压扁的成因。
        const bool portrait = uprightPortrait_.load();
        const float scale = portrait
                ? std::max(static_cast<float>(targetWidth) / videoW_,
                           static_cast<float>(targetHeight) / videoH_)
                : std::min(static_cast<float>(targetWidth) / videoW_,
                           static_cast<float>(targetHeight) / videoH_);
        vpW = static_cast<int>(videoW_ * scale);
        vpH = static_cast<int>(videoH_ * scale);
        vpX = (targetWidth - vpW) / 2;
        vpY = (targetHeight - vpH) / 2;
    }
    glViewport(vpX, vpY, vpW, vpH);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    // ---- 相机画面 ----
    glDisable(GL_BLEND);
    glUseProgram(cameraProgram_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, cameraTex_);
    glUniform1i(camSamplerLoc_, 0);

    // 关键：方向只在纹理坐标上旋转（stMatrix * R），几何始终铺满视口。
    // 这样竖屏输出时把 1920x1080 的画面转 90° 填进 1080x1920，像素不变形。
    float uvRot[16];
    rotationMatrix2d(rotationDeg_, uvRot);
    float texM[16];
    multiply4(texMatrix_, uvRot, texM);
    // 按 u 轴映射方向动态判断：不同机型变换矩阵可能自带 90°，写死横/竖屏会压扁
    uprightPortrait_ = std::fabs(texM[1]) > std::fabs(texM[0]);
    glUniformMatrix4fv(camTexMatrixLoc_, 1, GL_FALSE, texM);
    // 玻璃通道要按同一套映射采样相机纹理：把视口与最终纹理矩阵记下来
    vpX_ = vpX;
    vpY_ = vpY;
    vpW_ = vpW;
    vpH_ = vpH;
    std::memcpy(lastTexM_, texM, sizeof(lastTexM_));

    const GLfloat identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(camMatrixLoc_, 1, GL_FALSE, identity);

    glEnableVertexAttribArray(camPosLoc_);
    glVertexAttribPointer(camPosLoc_, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(camTexLoc_);
    glVertexAttribPointer(camTexLoc_, 2, GL_FLOAT, GL_FALSE, 0, kTexCoord);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(camPosLoc_);
    glDisableVertexAttribArray(camTexLoc_);

    // ---- 水印 ----
    // 画面已经是「正向」的（旋转已经烘进像素），水印不需要再转。
    // 预览画面不叠加水印，只有编码器/预录的输出画幅才烧进去。
    if (!withWatermark) return;

    // 四个角各画一块。anchor* 决定以哪条边对齐：
    //  - 左上/左下：leftFrac 是左边界；右上/右下：leftFrac 是右边界
    //  - 左上/右上：bottomFrac 是上边界；左下/右下：bottomFrac 是下边界
    bool anyPresent = false;
    for (const WatermarkSlot& s : wmSlots_) {
        if (s.present && s.tex && s.texW > 0 && s.texH > 0) {
            anyPresent = true;
            break;
        }
    }
    if (!anyPresent) return;

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);  // 预乘 alpha
    glUseProgram(watermarkProgram_);
    glActiveTexture(GL_TEXTURE0);
    glUniform1i(wmSamplerLoc_, 0);
    glEnableVertexAttribArray(wmPosLoc_);
    glVertexAttribPointer(wmPosLoc_, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(wmTexLoc_);
    glVertexAttribPointer(wmTexLoc_, 2, GL_FLOAT, GL_FALSE, 0, kTexCoordFlipY);

    for (const WatermarkSlot& s : wmSlots_) {
        if (!s.present || s.tex == 0 || s.texW <= 0 || s.texH <= 0) continue;

        const float aspect = static_cast<float>(s.texW) / static_cast<float>(s.texH);
        const float wNdc = 2.0f * s.widthFrac;
        const float hNdc = 2.0f * (s.widthFrac * videoW_ / aspect) / videoH_;
        const float cx = s.anchorLeft
                         ? (-1.0f + wNdc * 0.5f + s.leftFrac * 2.0f)
                         : (1.0f - wNdc * 0.5f - s.leftFrac * 2.0f);
        const float cy = s.anchorBottom
                         ? (-1.0f + hNdc * 0.5f + s.bottomFrac * 2.0f)
                         : (1.0f - hNdc * 0.5f - s.bottomFrac * 2.0f);

        const float sx = wNdc * 0.5f;
        const float sy = hNdc * 0.5f;

        const float matrix[16] = {
                sx,  0.f, 0.f, 0.f,
                0.f, sy,  0.f, 0.f,
                0.f, 0.f, 1.f, 0.f,
                cx,  cy,  0.f, 1.f,
        };

        glBindTexture(GL_TEXTURE_2D, s.tex);
        glUniformMatrix4fv(wmMatrixLoc_, 1, GL_FALSE, matrix);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    glDisableVertexAttribArray(wmPosLoc_);
    glDisableVertexAttribArray(wmTexLoc_);
    glDisable(GL_BLEND);
}

// ---------------------------------------------------------------- 命令投递

void GlRenderer::post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(lock_);
        if (!running_) return;
        commands_.push_back(std::move(fn));
    }
    cv_.notify_one();
}

bool GlRenderer::postAndWait(const std::function<void()>& fn) {
    struct WaitState {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
    };
    auto state = std::make_shared<WaitState>();
    {
        std::lock_guard<std::mutex> lk(lock_);
        if (!running_) return false;
        commands_.push_back([state, fn]() {
            fn();
            {
                std::lock_guard<std::mutex> l(state->m);
                state->done = true;
            }
            state->cv.notify_one();
        });
    }
    cv_.notify_one();
    std::unique_lock<std::mutex> lk(state->m);
    return state->cv.wait_for(lk, std::chrono::seconds(5), [&] { return state->done; });
}

bool GlRenderer::setPreviewWindow(ANativeWindow* window, int viewWidth, int viewHeight) {
    // 异步投递：录像时渲染线程可能被编码器 swap 阻塞几百毫秒，
    // 用同步等待容易超时，导致预览表面再也挂不上去（表现就是录像时预览全黑）。
    post([this, window, viewWidth, viewHeight]() {
        if (previewSurface_ != EGL_NO_SURFACE) {
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(display_, previewSurface_);
            previewSurface_ = EGL_NO_SURFACE;
        }
        if (previewWindow_) {
            ANativeWindow_release(previewWindow_);
            previewWindow_ = nullptr;
        }
        previewW_ = viewWidth;
        previewH_ = viewHeight;
        if (!window) return;
        previewWindow_ = window;
        previewSurface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
        if (previewSurface_ == EGL_NO_SURFACE) {
            LOGW("create preview EGL surface failed 0x%x", eglGetError());
        } else {
            LOGI("preview window attached %dx%d", viewWidth, viewHeight);
        }
    });
    return true;
}

void GlRenderer::updatePreviewSize(int viewWidth, int viewHeight) {
    post([this, viewWidth, viewHeight]() {
        previewW_ = viewWidth;
        previewH_ = viewHeight;
    });
}

void GlRenderer::setPreviewVisible(bool visible) {
    post([this, visible]() { previewVisible_ = visible; });
}

void GlRenderer::setVideoSize(int width, int height) {
    post([this, width, height]() {
        videoW_ = width;
        videoH_ = height;
        // 预览缩放要读 uprightPortrait_，而它正常由 drawScene 每帧按变换矩阵算出。
        // 出首帧之前先用目标画幅给个初值，否则竖屏机首帧会闪一下黑边；
        // 之后每帧都会被真实变换矩阵覆盖，画幅变化时也能立刻跟上。
        uprightPortrait_ = height > width;
    });
}

bool GlRenderer::setEncoderWindow(ANativeWindow* window) {
    return postAndWait([this, window]() {
        if (encoderSurface_ != EGL_NO_SURFACE) {
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(display_, encoderSurface_);
            encoderSurface_ = EGL_NO_SURFACE;
        }
        if (encoderWindow_) {
            ANativeWindow_release(encoderWindow_);
            encoderWindow_ = nullptr;
        }
        if (!window) return;
        encoderWindow_ = window;
        encoderSurface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
        if (encoderSurface_ == EGL_NO_SURFACE) {
            LOGW("create encoder EGL surface failed 0x%x", eglGetError());
        }
    });
}

void GlRenderer::clearEncoderWindow() {
    setEncoderWindow(nullptr);
}

void GlRenderer::setPreRecordWindow(ANativeWindow* window) {
    // 同步：调用方交接/摘除后紧接着就要 join 编码器线程，
    // 必须保证渲染线程已停止往这个 Surface 出帧，否则编码器缓冲满会卡死 GL。
    postAndWait([this, window]() {
        if (preRecordSurface_ != EGL_NO_SURFACE) {
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(display_, preRecordSurface_);
            preRecordSurface_ = EGL_NO_SURFACE;
        }
        if (preRecordWindow_) {
            ANativeWindow_release(preRecordWindow_);
            preRecordWindow_ = nullptr;
        }
        if (!window) return;
        preRecordWindow_ = window;
        preRecordSurface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
        if (preRecordSurface_ == EGL_NO_SURFACE) {
            LOGW("create pre-record EGL surface failed 0x%x", eglGetError());
        } else {
            LOGI("pre-record window attached");
        }
    });
}

void GlRenderer::setRecording(bool recording) {
    // 必须同步：返回后保证不会再往编码器 Surface 出帧，
    // 调用方紧接着调用 MediaRecorder.stop() 才是安全的。
    postAndWait([this, recording]() { recording_ = recording; });
}

bool GlRenderer::promotePreRecordToEncoder() {
    bool promoted = false;
    // 同步：返回后归属已经切换完，调用方紧接着才能放心让录制器接管编码器
    bool posted = postAndWait([this, &promoted]() {
        if (preRecordSurface_ == EGL_NO_SURFACE) return;
        // 同一块 EGLSurface 换归属，不销毁不重建：渲染线程下一帧就画到
        // encoderSurface_ 上，与上一帧完全连续，中途没有「什么都不画」的窗口。
        if (encoderSurface_ != EGL_NO_SURFACE) {
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(display_, encoderSurface_);
            encoderSurface_ = EGL_NO_SURFACE;
        }
        if (encoderWindow_) {
            ANativeWindow_release(encoderWindow_);
            encoderWindow_ = nullptr;
        }
        encoderSurface_ = preRecordSurface_;
        encoderWindow_ = preRecordWindow_;
        preRecordSurface_ = EGL_NO_SURFACE;
        preRecordWindow_ = nullptr;
        // 预录与录像互斥，置位后 renderFrame 只画编码器这一路
        recording_ = true;
        promoted = true;
        LOGI("pre-record promoted to encoder, no gap");
    });
    return posted && promoted;
}

void GlRenderer::onFrameAvailable() {
    {
        std::lock_guard<std::mutex> lk(lock_);
        framePending_ = true;
    }
    cv_.notify_one();
}
