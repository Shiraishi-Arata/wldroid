package nu.shel.wldroid.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Unit tests for [ClipboardBridgeLoopGuard].
 *
 * The bridged behaviour - `AndroidClipboardBridge.start/stop`, Compose
 * lifecycle wiring, pipe framing - depends on Android system services
 * and lives in instrumented / Storybook coverage. These tests focus
 * exclusively on the pure-logic guard that decides which clipboard
 * messages are round-trip echoes.
 */
class ClipboardBridgeLoopGuardTest {

    @Test
    fun `single guest-to-Android record suppresses the matching echo`() {
        val guard = ClipboardBridgeLoopGuard()
        guard.recordGuestToAndroid("hello")
        // Echo from Android should be suppressed - we just wrote it.
        assertFalse(guard.shouldSendAndroidToGuest("hello"))
        // Subsequent identical Android-originated text (record cleared
        // by the suppression above) must be forwarded.
        assertTrue(guard.shouldSendAndroidToGuest("hello"))
    }

    @Test
    fun `single Android-to-guest record suppresses the matching echo`() {
        val guard = ClipboardBridgeLoopGuard()
        guard.recordAndroidToGuest("world")
        assertFalse(guard.shouldApplyGuestToAndroid("world"))
        assertTrue(guard.shouldApplyGuestToAndroid("world"))
    }

    @Test
    fun `rapid AB sequence preserves both records for echo suppression`() {
        // Repro from the deep review: Android writes "A" then immediately
        // "B"; both echoes return; a single-slot guard would let "A"
        // overwrite "B" on the Android side. The bounded multiset must
        // suppress both echoes regardless of the order they arrive.
        val guard = ClipboardBridgeLoopGuard()
        guard.recordAndroidToGuest("A")
        guard.recordAndroidToGuest("B")
        assertFalse(guard.shouldApplyGuestToAndroid("A"))
        assertFalse(guard.shouldApplyGuestToAndroid("B"))
        // After both have been consumed once, a third fresh "A" is
        // genuinely new and must be applied.
        assertTrue(guard.shouldApplyGuestToAndroid("A"))
    }

    @Test
    fun `interleaved AB then BA still suppresses both echoes`() {
        val guard = ClipboardBridgeLoopGuard()
        guard.recordAndroidToGuest("A")
        guard.recordAndroidToGuest("B")
        // Echoes can arrive in either order.
        assertFalse(guard.shouldApplyGuestToAndroid("B"))
        assertFalse(guard.shouldApplyGuestToAndroid("A"))
    }

    @Test
    fun `capacity bound drops oldest records`() {
        val guard = ClipboardBridgeLoopGuard(capacity = 3)
        guard.recordAndroidToGuest("1")
        guard.recordAndroidToGuest("2")
        guard.recordAndroidToGuest("3")
        guard.recordAndroidToGuest("4") // evicts "1"
        // "1" is no longer remembered; any fresh "1" from guest should
        // be applied (treated as a real new value).
        assertTrue(guard.shouldApplyGuestToAndroid("1"))
        // The other three are still remembered.
        assertFalse(guard.shouldApplyGuestToAndroid("2"))
        assertFalse(guard.shouldApplyGuestToAndroid("3"))
        assertFalse(guard.shouldApplyGuestToAndroid("4"))
    }

    @Test
    fun `directions are independent`() {
        val guard = ClipboardBridgeLoopGuard()
        guard.recordGuestToAndroid("same")
        // Recording in one direction does not suppress the other.
        assertTrue(guard.shouldApplyGuestToAndroid("same"))
        // But it does suppress the matching Android echo.
        assertFalse(guard.shouldSendAndroidToGuest("same"))
    }

    @Test
    fun `reset clears both directions`() {
        val guard = ClipboardBridgeLoopGuard()
        guard.recordGuestToAndroid("g")
        guard.recordAndroidToGuest("a")
        guard.reset()
        assertTrue(guard.shouldSendAndroidToGuest("g"))
        assertTrue(guard.shouldApplyGuestToAndroid("a"))
    }

    @Test
    fun `duplicate listener fire only suppresses one echo`() {
        // Double-fire is the OEM behaviour where one setPrimaryClip
        // causes the listener to fire twice. The first fire is the
        // suppressed round-trip; the second is observable as a
        // redundant Android-to-guest forward. We accept the duplicate
        // forward because the native side is idempotent when the new
        // selection equals the current one; the alternative (keep
        // suppressing) would break legitimate "copy the same text
        // twice" flows.
        val guard = ClipboardBridgeLoopGuard()
        guard.recordGuestToAndroid("hi")
        assertFalse(guard.shouldSendAndroidToGuest("hi"))   // first fire
        assertTrue(guard.shouldSendAndroidToGuest("hi"))    // second fire
    }

    @Test
    fun `records same text multiple times for multi-write workflows`() {
        // Sending "x" twice from Android (rapid double copy) records
        // two entries; echoes for both must be suppressed.
        val guard = ClipboardBridgeLoopGuard()
        guard.recordAndroidToGuest("x")
        guard.recordAndroidToGuest("x")
        assertFalse(guard.shouldApplyGuestToAndroid("x"))
        assertFalse(guard.shouldApplyGuestToAndroid("x"))
        assertTrue(guard.shouldApplyGuestToAndroid("x"))
    }

    @Test
    fun `capacity is configurable`() {
        val small = ClipboardBridgeLoopGuard(capacity = 1)
        small.recordAndroidToGuest("a")
        small.recordAndroidToGuest("b") // evicts "a"
        assertTrue(small.shouldApplyGuestToAndroid("a"))
        assertFalse(small.shouldApplyGuestToAndroid("b"))
    }

    @Test
    fun `default capacity supports realistic bursts`() {
        val guard = ClipboardBridgeLoopGuard()
        repeat(8) { guard.recordAndroidToGuest("e$it") }
        repeat(8) { i ->
            assertEquals(
                "entry $i should still be remembered",
                false,
                guard.shouldApplyGuestToAndroid("e$i"),
            )
        }
    }
}
