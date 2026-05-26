package nu.shel.wldroid.compositor

import kotlinx.coroutines.flow.first
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.lang.reflect.Method

/**
 * Unit tests for [CompositorInput].
 *
 * Where possible these drive a fake [CompositorServer] subclass that
 * overrides the JNI methods so the delegation, the runtime bridge
 * flow, and the early-validation paths are exercised. The remaining
 * reflection-based assertions confirm the public surface stays in
 * shape but no longer pin an exact method count - the deep review
 * called out that a hard count just churns on every legitimate
 * refactor.
 */
class CompositorInputTest {

    /** Records every native call made through the JNI surface. */
    private class FakeServer : CompositorServer() {
        var bridgeEnabled: Boolean? = null
        var clipboardText: String? = null
        var fdReturn: Int = -1

        override fun nativeSetAndroidClipboardBridgeEnabled(enabled: Boolean) {
            bridgeEnabled = enabled
        }

        override fun nativeGetClipboardPipeFd(): Int = fdReturn

        override fun nativeSetClipboardText(text: String) {
            clipboardText = text
        }
    }

    @Test
    fun `setAndroidClipboardBridgeEnabled forwards to native and updates state flow`() {
        val server = FakeServer()
        val input = CompositorInput(server, initialAndroidClipboardBridgeEnabled = false)

        assertFalse(
            "initial flow value should reflect constructor argument",
            input.androidClipboardBridgeEnabled.value,
        )

        input.setAndroidClipboardBridgeEnabled(true)
        assertEquals(true, server.bridgeEnabled)
        assertTrue(input.androidClipboardBridgeEnabled.value)

        input.setAndroidClipboardBridgeEnabled(false)
        assertEquals(false, server.bridgeEnabled)
        assertFalse(input.androidClipboardBridgeEnabled.value)
    }

    @Test
    fun `initial bridge state flow value defaults to constructor argument`() {
        val server = FakeServer()
        val enabled = CompositorInput(server, initialAndroidClipboardBridgeEnabled = true)
        val disabled = CompositorInput(server, initialAndroidClipboardBridgeEnabled = false)

        assertTrue(enabled.androidClipboardBridgeEnabled.value)
        assertFalse(disabled.androidClipboardBridgeEnabled.value)
    }

    @Test
    fun `androidClipboardBridgeEnabled flow emits new values on toggle`() = runBlocking {
        val server = FakeServer()
        val input = CompositorInput(server, initialAndroidClipboardBridgeEnabled = false)
        input.setAndroidClipboardBridgeEnabled(true)
        // first() honours the current StateFlow value without blocking.
        assertTrue(input.androidClipboardBridgeEnabled.first())
    }

    @Test
    fun `setClipboardText forwards text verbatim to native`() {
        val server = FakeServer()
        val input = CompositorInput(server)
        input.setClipboardText("hello, world")
        assertEquals("hello, world", server.clipboardText)
    }

    @Test
    fun `getClipboardPipeFd returns the value the native bridge produces`() {
        val server = FakeServer().apply { fdReturn = 42 }
        val input = CompositorInput(server)
        assertEquals(42, input.getClipboardPipeFd())
    }

    @Test
    fun `getClipboardPipeFd returns negative when bridge unavailable`() {
        val server = FakeServer().apply { fdReturn = -1 }
        val input = CompositorInput(server)
        assertTrue(input.getClipboardPipeFd() < 0)
    }

    @Test
    fun `clipboard public methods are present with the expected signatures`() {
        // Lightweight reflection check kept from the previous suite to
        // catch accidental signature drift. The exact method count
        // assertion was dropped: it produced churn on every legitimate
        // refactor without catching behavioral regressions.
        val enable = findMethod("setAndroidClipboardBridgeEnabled")
        assertNotNull("setAndroidClipboardBridgeEnabled should exist", enable)
        assertEquals(1, enable!!.parameterTypes.size)
        assertEquals(Boolean::class.java, enable.parameterTypes[0])

        val fd = findMethod("getClipboardPipeFd")
        assertNotNull("getClipboardPipeFd should exist", fd)
        assertEquals(0, fd!!.parameterTypes.size)
        assertEquals(Int::class.java, fd.returnType)

        val setText = findMethod("setClipboardText")
        assertNotNull("setClipboardText should exist", setText)
        assertEquals(1, setText!!.parameterTypes.size)
        assertEquals(String::class.java, setText.parameterTypes[0])
    }

    @Test
    fun `input methods are present with the expected signatures`() {
        // Pin a stable set of method names so accidental removal of an
        // input forwarder gets caught. Additions do not break this
        // assertion (which is the deliberate change from the prior
        // method-count check).
        val publicMethodNames = CompositorInput::class.java.declaredMethods
            .map { it.name }
            .toSet()
        val expected = setOf(
            "sendTouchEvent",
            "sendKeyEvent",
            "sendPointerMotion",
            "sendPointerButton",
            "sendPointerScroll",
            "commitText",
            "deleteSurroundingText",
            "deleteSurroundingTextInCodePoints",
            "notifyImeShown",
            "notifyImeHidden",
            "getImePipeFd",
            "hasActiveTextInput",
            "setAndroidClipboardBridgeEnabled",
            "getClipboardPipeFd",
            "setClipboardText",
        )
        val missing = expected - publicMethodNames
        assertTrue("missing methods: $missing", missing.isEmpty())
    }

    private fun findMethod(name: String): Method? =
        CompositorInput::class.java.declaredMethods.find { it.name == name }
}
