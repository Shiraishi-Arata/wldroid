package nu.shel.wldroid.compositor

import android.view.Surface

/**
 * Low-level wrapper around the native wlroots compositor.
 * This is the JNI bridge class. Native methods are registered here via JNI_OnLoad.
 */
open class CompositorServer {
    companion object {
        init {
            try {
                System.loadLibrary("wldroid-compositor")
            } catch (e: UnsatisfiedLinkError) {
                // Host unit tests run on the JVM without the native
                // library. Tests subclass CompositorServer and override
                // the JNI methods they care about; production
                // consumers always have the library on the lib path.
            }
        }
    }

    // Compositor lifecycle
    external fun nativeStartCompositor(
        surface: Surface,
        cacheDir: String,
        xkbBasePath: String,
        xwaylandEnabled: Boolean,
        androidClipboardBridgeEnabled: Boolean,
    )
    external fun nativeStopCompositor()
    external fun nativePauseCompositor()
    external fun nativeResumeCompositor(surface: Surface)
    external fun nativeGetSocketName(): String?
    external fun nativeGetClientCount(): Int
    external fun nativeGetXWaylandDisplay(): String?
    external fun nativeResizeOutput(width: Int, height: Int)

    // Input
    external fun nativeSendTouchEvent(id: Int, action: Int, x: Float, y: Float, timestampMs: Long)
    external fun nativeSendKeyEvent(androidKeyCode: Int, action: Int, timestampMs: Long)
    external fun nativeSendPointerMotion(x: Float, y: Float, timestampMs: Long)
    external fun nativeSendPointerButton(button: Int, action: Int, timestampMs: Long)
    external fun nativeSendPointerScroll(dx: Float, dy: Float, timestampMs: Long)

    // IME
    external fun nativeCommitText(text: String)
    external fun nativeDeleteSurroundingText(beforeLength: Int, afterLength: Int)
    external fun nativeDeleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int)
    external fun nativeImeShown()
    external fun nativeImeHidden()
    external fun nativeGetImePipeFd(): Int
    external fun nativeHasActiveTextInput(): Boolean

    // Clipboard bridge (host-side ClipboardManager <-> guest Wayland selection).
    // These three are `open` so unit tests can subclass `CompositorServer`
    // and override the JNI methods without loading the native library.
    open external fun nativeSetAndroidClipboardBridgeEnabled(enabled: Boolean)
    open external fun nativeGetClipboardPipeFd(): Int
    open external fun nativeSetClipboardText(text: String)

    // Test
    external fun nativeStartTestClient()
}
