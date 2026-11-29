// GLSL ES 2.0 着色器源码。
// 之所以用 ES 2.0：兼容性最好，且这套逻辑（一个 OES 采样 + 一个 RGBA 叠加）
// 在 ES 2.0 上已经是纯 GPU 完成，没必要上 3.0。
#pragma once

// 顶点着色器：aPos 是 NDC 坐标，aTex 是纹理坐标，
// uMatrix 用来做「平移 + 旋转 + 缩放」（相机画面用单位矩阵，水印用变换矩阵）。
static const char* kVertexShader = R"(
attribute vec4 aPos;
attribute vec2 aTex;
uniform mat4 uMatrix;
varying vec2 vTex;
void main() {
    vTex = aTex;
    gl_Position = uMatrix * aPos;
}
)";

// 相机画面：samplerExternalOES 直接把摄像头 SurfaceTexture 的 OES 纹理采样出来，
// CPU 完全不碰像素，这是省电的关键。
static const char* kCameraFragment = R"(
#extension GL_OES_EGL_image_external : require
precision mediump float;
varying vec2 vTex;
uniform samplerExternalOES sTex;
uniform mat4 uTexMatrix;
void main() {
    vec2 uv = (uTexMatrix * vec4(vTex, 0.0, 1.0)).xy;
    gl_FragColor = texture2D(sTex, uv);
}
)";

// 水印：普通 2D 纹理，带预乘 alpha，混合方式在 C++ 里设为 ONE / ONE_MINUS_SRC_ALPHA
static const char* kWatermarkFragment = R"(
precision mediump float;
varying vec2 vTex;
uniform sampler2D sTex;
void main() {
    gl_FragColor = texture2D(sTex, vTex);
}
)";

// 底部操作坞的「液态玻璃」按钮。
//
// 关键在于：玻璃后面看到的是**真实的相机画面**，不是一张背景图。相机纹理本来就在
// GPU 上（samplerExternalOES），所以这里直接按「这块方形在预览四边形里的位置」
// 换算纹理坐标，再做透镜折射 + 模糊 + 边缘高光 —— 零 CPU 拷贝、零额外读回。
//
// 之所以不走 Compose 那套 drawBackdrop：预览是 SurfaceView，由系统合成，
// Compose/Canvas 根本采不到它的像素；在 GL 里画才是唯一能拿到实时画面的位置。
//
// uFill 是底色（玻璃=几乎透明，录像键=红，录像中=深底），uRim 是边缘高光颜色。
static const char* kGlassFragment = R"(
#extension GL_OES_EGL_image_external : require
precision mediump float;
varying vec2 vTex;              // 按钮方框内的局部坐标 0..1（GL 方向：y=0 在下）
uniform samplerExternalOES sTex;
uniform mat4 uTexMatrix;        // 相机 SurfaceTexture 变换矩阵（与预览同一份）
uniform vec2 uTexOrigin;        // 这块方框在预览纹理坐标里的起点
uniform vec2 uTexScale;         // 这块方框在纹理坐标里的跨度
uniform vec2 uPxToUV;           // 1 个表面像素对应的纹理坐标步长
uniform vec4 uFill;             // rgb 底色 + a 混合强度
uniform vec3 uRim;              // 边缘高光颜色

vec3 sampleCam(vec2 uv) {
    return texture2D(sTex, (uTexMatrix * vec4(uv, 0.0, 1.0)).xy).rgb;
}

void main() {
    vec2 p = vTex * 2.0 - 1.0;          // [-1,1]，y=1 在上
    float d = length(p);
    if (d > 1.0) discard;
    float aa = smoothstep(1.0, 0.988, d);   // 边缘抗锯齿（约 1px，不能糊）

    // 透镜：越靠外，采样点越向圆心收 —— 这正是凸透镜把边缘画面「压进来」的效果
    float rim = smoothstep(0.45, 1.0, d);
    vec2 dir = p / max(d, 1e-4);
    vec2 local = (p - dir * (0.13 * rim * rim)) * 0.5 + 0.5;

    // 磨砂取样。相机纹理是 YUV 外部纹理，**每次采样都要做一次 YUV→RGB**，
    // 所以采样次数直接等于这个 pass 的主要成本（低端 GPU 上尤其明显）。
    //   · 红实心键（uFill.a > 0.8）几乎看不透，取一次就够；
    //   · 玻璃键取五次（中心 + 十字），半径放大到 4.2px 补偿，
    //     观感与九抽样几乎一致，采样量少一半以上。
    vec2 uv = uTexOrigin + local * uTexScale;
    vec3 col;
    if (uFill.a > 0.8) {
        col = sampleCam(uv);
    } else {
        vec2 st = uPxToUV * 4.2;
        col = sampleCam(uv) * 0.36;
        col += sampleCam(uv + vec2(st.x, 0.0)) * 0.16;
        col += sampleCam(uv - vec2(st.x, 0.0)) * 0.16;
        col += sampleCam(uv + vec2(0.0, st.y)) * 0.16;
        col += sampleCam(uv - vec2(0.0, st.y)) * 0.16;
    }

    // vibrancy：略提饱和与对比，玻璃后面的画面更通透（对应库里的 vibrancy()）
    float lum = dot(col, vec3(0.299, 0.587, 0.114));
    col = mix(vec3(lum), col, 1.12);
    col = (col - 0.5) * 1.06 + 0.5;

    // 底色：玻璃只压一点点冷色，录像键换成红
    col = mix(col, uFill.rgb, uFill.a);

    // 内缘柔光：越靠边越亮，与外沿接成一道厚度
    col += vec3(pow(rim, 4.0) * 0.07);

    // 边缘高光：一圈细亮环，上半部更亮（球面受光）
    float topBias = clamp(p.y * 0.5 + 0.5, 0.0, 1.0);
    float ring = smoothstep(0.955, 0.998, d);
    col = mix(col, uRim, ring * (0.32 + 0.52 * topBias));

    // 内阴影：下半部内侧压一点，做出玻璃的厚度
    col *= (1.0 - smoothstep(0.6, 0.97, d) * (1.0 - topBias) * 0.20);

    gl_FragColor = vec4(col, aa);
}
)";
