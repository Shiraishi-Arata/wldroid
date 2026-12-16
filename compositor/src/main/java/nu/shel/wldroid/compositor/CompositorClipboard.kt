package nu.shel.wldroid.compositor

import java.nio.charset.StandardCharsets

/** Controls text clipboard synchronization for a running compositor session. */
class CompositorClipboard(private val server: CompositorServer) {
    fun setEnabled(enabled: Boolean) {
        server.nativeSetClipboardEnabled(enabled)
    }

    /** Queues UTF-8 text for publication as the Wayland seat selection. */
    fun setText(text: String) {
        server.nativeSetClipboardText(text.toByteArray(StandardCharsets.UTF_8))
    }

    /**
     * Read end of the native-to-Android pipe. Each frame is a four-byte
     * big-endian length followed by that many UTF-8 bytes.
     */
    fun getPipeFd(): Int = server.nativeGetClipboardPipeFd()
}
