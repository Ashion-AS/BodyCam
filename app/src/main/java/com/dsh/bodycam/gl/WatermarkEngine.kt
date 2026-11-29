package com.dsh.bodycam.gl

import android.graphics.Bitmap
import android.graphics.SurfaceTexture
import android.view.Surface

/**
 * JNI 门面：方法名与 cpp/jni_bridge.cpp 中的符号一一对应。
 * 改签名时两边必须同时改，否则会抛 UnsatisfiedLinkError。
 */
object WatermarkEngine {
    init {
        System.loadLibrary("bodycam")
    }

    external fun nativeCreate(videoWidth: Int, videoHeight: Int): Long
    external fun nativeCameraTexture(handle: Long): Int
    external fun nativeIsPortrait(handle: Long): Boolean
    external fun nativeAttachSurfaceTexture(handle: Long, surfaceTexture: SurfaceTexture): Boolean
    external fun nativeSetPreviewWindow(handle: Long, surface: Surface?, viewWidth: Int, viewHeight: Int): Boolean
    external fun nativeUpdatePreviewSize(handle: Long, viewWidth: Int, viewHeight: Int)
    external fun nativeSetPreviewVisible(handle: Long, visible: Boolean)
    external fun nativeSetVideoSize(handle: Long, width: Int, height: Int)
    external fun nativeSetEncoderWindow(handle: Long, surface: Surface): Boolean
    external fun nativeClearEncoderWindow(handle: Long)
    external fun nativeSetPreRecordSurface(handle: Long, surface: Surface?)
    external fun nativePromotePreRecordToEncoder(handle: Long): Boolean
    external fun nativeSetRecording(handle: Long, recording: Boolean)

    /**
     * 操作坞的液态玻璃按钮：每 4 个 float 描述一颗
     * cx, cy, r, style（屏幕像素、左上角原点；style 0=玻璃 1=红实心 2=录像中）。
     * 传空数组即清掉。
     */
    external fun nativeSetGlassButtons(handle: Long, data: FloatArray)

    /** 玻璃层是否可用（老驱动编不出片元着色器时调用方要退回 XML 底） */
    external fun nativeGlassSupported(handle: Long): Boolean
    external fun nativeSetWatermark(
        handle: Long,
        slot: Int,
        bitmap: Bitmap,
        leftFrac: Float,
        bottomFrac: Float,
        widthFrac: Float,
        anchorLeft: Boolean,
        anchorBottom: Boolean
    )
    external fun nativeClearWatermark(handle: Long, slot: Int)
    external fun nativeSetRotation(handle: Long, degrees: Float)
    external fun nativeOnFrameAvailable(handle: Long)
    external fun nativeRelease(handle: Long)
}
