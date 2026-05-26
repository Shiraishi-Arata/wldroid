package nu.shel.wldroid.compositor

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Input dispatcher that forwards Android input events to the native
 * compositor, plus a handful of clipboard helpers used by the
 * `AndroidClipboardBridge` in the `:ui` module. The clipboard methods
 * are public to keep this class compatible with consumers that wire
 * their own clipboard flow, but the `setClipboardText` /
 * `getClipboardPipeFd` pair is intended for that bridge.
 */
class CompositorInput internal constructor(
    private val server: CompositorServer,
    initialAndroidClipboardBridgeEnabled: Boolean = false,
) {
    /**
     * Source of truth for the Android clipboard bridge enabled state.
     * Defaults to the value `CompositorConfig.androidClipboardBridgeEnabled`
     * held at startup. Flipping this drives both the native atomic and
     * the Kotlin-side `CompositorSurface` lifecycle (which observes the
     * flow and starts / stops the bridge on each transition).
     */
    private val _androidClipboardBridgeEnabled =
        MutableStateFlow(initialAndroidClipboardBridgeEnabled)

    /** Observable bridge enabled state (see [setAndroidClipboardBridgeEnabled]). */
    val androidClipboardBridgeEnabled: StateFlow<Boolean> =
        _androidClipboardBridgeEnabled.asStateFlow()

    fun sendTouchEvent(id: Int, action: Int, x: Float, y: Float, timestampMs: Long) {
        server.nativeSendTouchEvent(id, action, x, y, timestampMs)
    }

    fun sendKeyEvent(androidKeyCode: Int, action: Int, timestampMs: Long) {
        server.nativeSendKeyEvent(androidKeyCode, action, timestampMs)
    }

    fun sendPointerMotion(x: Float, y: Float, timestampMs: Long) {
        server.nativeSendPointerMotion(x, y, timestampMs)
    }

    fun sendPointerButton(button: Int, action: Int, timestampMs: Long) {
        server.nativeSendPointerButton(button, action, timestampMs)
    }

    fun sendPointerScroll(dx: Float, dy: Float, timestampMs: Long) {
        server.nativeSendPointerScroll(dx, dy, timestampMs)
    }

    fun commitText(text: String) {
        server.nativeCommitText(text)
    }

    fun deleteSurroundingText(beforeLength: Int, afterLength: Int) {
        server.nativeDeleteSurroundingText(beforeLength, afterLength)
    }

    fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int) {
        server.nativeDeleteSurroundingTextInCodePoints(beforeLength, afterLength)
    }

    fun notifyImeShown() {
        server.nativeImeShown()
    }

    fun notifyImeHidden() {
        server.nativeImeHidden()
    }

    fun getImePipeFd(): Int = server.nativeGetImePipeFd()

    fun hasActiveTextInput(): Boolean = server.nativeHasActiveTextInput()

    /**
     * Enable or disable the Android clipboard bridge for this running
     * compositor. Updates both the native atomic that gates the
     * compositor's selection forwarding and the [androidClipboardBridgeEnabled]
     * flow that the Compose `CompositorSurface` observes.
     *
     * Initial value is taken from
     * `CompositorConfig.androidClipboardBridgeEnabled` at startup; call
     * this to flip it at runtime (for example, in response to a host
     * DLP policy change).
     */
    fun setAndroidClipboardBridgeEnabled(enabled: Boolean) {
        server.nativeSetAndroidClipboardBridgeEnabled(enabled)
        _androidClipboardBridgeEnabled.value = enabled
    }

    /**
     * Return a duplicated read fd for guest-to-Android clipboard events.
     * The native side uses `F_DUPFD_CLOEXEC` so the duplicate carries the
     * close-on-exec flag. The caller owns the returned fd and must close
     * it. Returns -1 if the compositor is not running or the event pipe
     * could not be created. Each call returns a fresh dup; callers
     * should fetch this once and reuse it for the bridge lifetime.
     */
    fun getClipboardPipeFd(): Int = server.nativeGetClipboardPipeFd()

    /**
     * Queue plain UTF-8 text from Android as the guest normal clipboard
     * selection. Inputs whose UTF-16 length exceeds the wire-format cap
     * (32 KiB) are dropped silently with a native warning log; the cap
     * is enforced both in C (before pinning the JNI string) and in the
     * compositor.
     *
     * Has no effect when the bridge is disabled via
     * [setAndroidClipboardBridgeEnabled] or
     * `CompositorConfig.androidClipboardBridgeEnabled = false`.
     */
    fun setClipboardText(text: String) {
        server.nativeSetClipboardText(text)
    }
}
