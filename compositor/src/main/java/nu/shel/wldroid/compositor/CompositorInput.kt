package nu.shel.wldroid.compositor

/**
 * Input dispatcher that forwards Android input events to the native compositor.
 */
class CompositorInput(private val server: CompositorServer) {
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
     * Enable or disable the Android clipboard bridge for this running compositor.
     * The bridge syncs plain text between Android `ClipboardManager` and the
     * guest Wayland selection. The initial state is set from
     * `CompositorConfig.androidClipboardBridgeEnabled` at startup; call this
     * to flip it at runtime (for example, in response to a host-side policy
     * change).
     */
    fun setAndroidClipboardBridgeEnabled(enabled: Boolean) {
        server.nativeSetAndroidClipboardBridgeEnabled(enabled)
    }

    /**
     * Return a duplicated read fd for guest-to-Android clipboard events.
     * The caller owns the returned fd and must close it. Returns -1 if the
     * bridge is disabled or no event pipe is available.
     */
    fun getClipboardPipeFd(): Int = server.nativeGetClipboardPipeFd()

    /** Queue plain text from Android as the guest normal clipboard selection. */
    fun setClipboardText(text: String) {
        server.nativeSetClipboardText(text)
    }
}
