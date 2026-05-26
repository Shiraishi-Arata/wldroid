package nu.shel.wldroid.ui

import com.google.common.truth.Truth.assertThat
import org.junit.Test

class AndroidClipboardBridgeTest {
    @Test
    fun `loop guard suppresses echoed guest text`() {
        val guard = ClipboardBridgeLoopGuard()

        guard.recordGuestToAndroid("hello")

        assertThat(guard.shouldSendAndroidToGuest("hello")).isFalse()
        assertThat(guard.shouldSendAndroidToGuest("different")).isTrue()
    }

    @Test
    fun `loop guard suppresses echoed Android text`() {
        val guard = ClipboardBridgeLoopGuard()

        guard.recordAndroidToGuest("hello")

        assertThat(guard.shouldApplyGuestToAndroid("hello")).isFalse()
        assertThat(guard.shouldApplyGuestToAndroid("different")).isTrue()
    }
}
