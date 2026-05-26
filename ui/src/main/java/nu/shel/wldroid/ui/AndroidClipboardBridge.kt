package nu.shel.wldroid.ui

import android.content.ClipData
import android.content.ClipDescription
import android.content.ClipboardManager
import android.os.Build
import android.os.ParcelFileDescriptor
import android.os.PersistableBundle
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import android.system.StructPollfd
import androidx.annotation.MainThread
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import nu.shel.wldroid.compositor.CompositorInput
import java.io.FileDescriptor
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Wire-format cap shared with the native side. Must match
 * `CLIPBOARD_MAX_TEXT_BYTES` in
 * `compositor/native/src/clipboard_util.h`.
 */
internal const val CLIPBOARD_MAX_TEXT_BYTES = 32 * 1024

/**
 * Length-prefix size shared with the native side. Must match
 * `CLIPBOARD_FRAME_HEADER_BYTES` in
 * `compositor/native/src/clipboard_util.h`.
 */
private const val CLIPBOARD_FRAME_HEADER_BYTES = 4

/** Capacity of the per-direction recent-text fingerprint multiset. */
private const val LOOP_GUARD_CAPACITY = 8

/**
 * `Os.poll` timeout used by the reader. The bridge wires a self-pipe
 * wake fd into the poll set, so cancellation on `stop()` is O(1); the
 * timeout is purely a safety net that lets the reader re-check
 * `isActive` if the wake fd somehow got out of sync. One second is
 * long enough that the idle bridge wakes at most once per second.
 */
private const val POLL_SAFETY_TIMEOUT_MS = 1000

/**
 * Bounded multiset of recently bridged clipboard payloads in each
 * direction. When the bridge writes "X" to the other side it remembers
 * "X"; when "X" comes back through the listener it is consumed from the
 * record and suppressed. The multiset is bounded (drop-oldest) and
 * `@Synchronized` so the contract holds even under rapid clipboard
 * activity, double-fire `OnPrimaryClipChangedListener` callbacks, and
 * the (unlikely) future caller running on a non-Main dispatcher.
 *
 * Replaces a single-slot `String?` design that lost suppression under
 * any of those conditions; in particular it now survives the A/B/A
 * race that previously let a stale guest selection echo overwrite a
 * fresh Android clipboard write.
 */
@MainThread
internal class ClipboardBridgeLoopGuard(
    private val capacity: Int = LOOP_GUARD_CAPACITY,
) {
    private val guestToAndroid: ArrayDeque<String> = ArrayDeque()
    private val androidToGuest: ArrayDeque<String> = ArrayDeque()

    @Synchronized
    fun recordGuestToAndroid(text: String) {
        record(guestToAndroid, text)
    }

    @Synchronized
    fun recordAndroidToGuest(text: String) {
        record(androidToGuest, text)
    }

    /**
     * Decide whether `text` arriving from Android should be forwarded to
     * the guest. Returns false (suppressed) if it matches an outstanding
     * guest-to-Android record; that record is consumed.
     */
    @Synchronized
    fun shouldSendAndroidToGuest(text: String): Boolean {
        return !guestToAndroid.remove(text)
    }

    /**
     * Decide whether `text` arriving from the guest event pipe should be
     * applied to Android. Returns false (suppressed) if it matches an
     * outstanding Android-to-guest record; that record is consumed.
     */
    @Synchronized
    fun shouldApplyGuestToAndroid(text: String): Boolean {
        return !androidToGuest.remove(text)
    }

    @Synchronized
    fun reset() {
        guestToAndroid.clear()
        androidToGuest.clear()
    }

    private fun record(deque: ArrayDeque<String>, text: String) {
        deque.addLast(text)
        while (deque.size > capacity) {
            deque.removeFirst()
        }
    }
}

/**
 * Bridges Android `ClipboardManager` and the guest Wayland selection.
 *
 * Threading: `start` / `stop` are Main-thread idempotent; the pipe
 * reader runs on `Dispatchers.IO`; `applyGuestClipboardText` hops back
 * to Main via `withContext`. JNI / binder calls happen outside the
 * lifecycle lock so a slow native shutdown cannot pin the Main thread
 * inside `synchronized` while the reader is also waiting on the lock
 * in its `finally`.
 *
 * The native side gates writes on its own atomic flag, so a host that
 * disables forwarding mid-stream sees no further frames. Stale frames
 * already in flight (between native flush and Kotlin read) are filtered
 * by the [closed] gate before they ever reach `setPrimaryClip`.
 *
 * Cancellation: `stop()` closes a self-pipe wake fd that the reader
 * includes in its `Os.poll` set. The reader observes POLLHUP on the
 * wake end immediately and exits without waiting for the safety
 * timeout. This addresses the deep-review concern that earlier
 * versions imposed up to 250 ms of cancellation latency and woke the
 * idle bridge four times per second.
 */
internal class AndroidClipboardBridge(
    private val clipboardManager: ClipboardManager,
    private val input: CompositorInput,
    private val scope: CoroutineScope,
    private val clipboardLabel: CharSequence = DEFAULT_CLIPBOARD_LABEL,
    private val loopGuard: ClipboardBridgeLoopGuard = ClipboardBridgeLoopGuard(),
) {
    private val lifecycleLock = Any()
    private var readerJob: Job? = null
    private var listener: ClipboardManager.OnPrimaryClipChangedListener? = null

    /**
     * Self-pipe wake fds. `wakeReadFd` is handed to the reader and is
     * always included in its pollFds. `wakeWriteFd` is owned by the
     * bridge lifecycle and is closed in `stop()` so the reader sees
     * POLLHUP and exits without waiting for the safety timeout. The
     * reader closes `wakeReadFd` in its `finally` block.
     */
    private var wakeReadFd: FileDescriptor? = null
    private var wakeWriteFd: FileDescriptor? = null

    /**
     * True once `stop` has been called. Reader hops back to Main after
     * `withContext`; this gate prevents a stale guest selection from
     * being applied to Android after the bridge was supposed to be
     * disabled.
     */
    @Volatile private var closed = false

    fun start() {
        val needsListener: Boolean
        val needsReader: Boolean
        val wakeReadSnapshot: FileDescriptor?
        synchronized(lifecycleLock) {
            if (closed) {
                // Treat reuse-after-stop as a no-op; consumers construct
                // a fresh bridge per enable transition.
                return
            }
            needsListener = listener == null
            needsReader = readerJob == null
            if (needsListener) {
                val l = ClipboardManager.OnPrimaryClipChangedListener {
                    sendAndroidClipboardToGuest()
                }
                listener = l
            }
            if (needsReader && wakeReadFd == null) {
                // Open the self-pipe under the lock so a concurrent
                // stop() either observes both fds or neither. Best
                // effort: the reader still cancels via the safety
                // timeout + `isActive` if pipe creation fails.
                val pipe = try {
                    // Os.pipe() returns two FileDescriptors with
                    // FD_CLOEXEC set by the platform; the bridge never
                    // writes to the pipe (it only closes the write end
                    // on stop()), so O_NONBLOCK is not needed. Os.pipe2
                    // is not part of the public Android SDK.
                    Os.pipe()
                } catch (_: ErrnoException) {
                    // Self-pipe is best effort; reader falls back to
                    // the safety timeout + isActive for cancellation.
                    null
                }
                if (pipe != null && pipe.size == 2) {
                    wakeReadFd = pipe[0]
                    wakeWriteFd = pipe[1]
                }
            }
            wakeReadSnapshot = wakeReadFd
            if (needsReader) {
                readerJob = scope.launch(Dispatchers.IO) {
                    readClipboardPipe(wakeReadSnapshot)
                }
            }
        }

        // Run binder / JNI calls outside the lock so a slow native
        // shutdown on another thread cannot stall start() on Main.
        if (needsListener) {
            listener?.let { clipboardManager.addPrimaryClipChangedListener(it) }
        }
        input.setAndroidClipboardBridgeEnabled(true)
        // Seed once on initial start; subsequent re-seeds on foreground
        // returns are driven from `CompositorSurface` via lifecycle.
        sendAndroidClipboardToGuest()
    }

    fun stop() {
        val listenerSnapshot: ClipboardManager.OnPrimaryClipChangedListener?
        val readerJobSnapshot: Job?
        val wakeWriteSnapshot: FileDescriptor?
        synchronized(lifecycleLock) {
            if (closed) return
            closed = true
            listenerSnapshot = listener
            readerJobSnapshot = readerJob
            wakeWriteSnapshot = wakeWriteFd
            listener = null
            readerJob = null
            wakeWriteFd = null
        }

        input.setAndroidClipboardBridgeEnabled(false)
        listenerSnapshot?.let { clipboardManager.removePrimaryClipChangedListener(it) }
        // Close the write end first so the reader observes POLLHUP on
        // the next iteration of `Os.poll` (immediate, not bounded by
        // POLL_SAFETY_TIMEOUT_MS). The reader closes the read end in
        // its finally block.
        wakeWriteSnapshot?.let {
            try {
                Os.close(it)
            } catch (_: ErrnoException) {
                // Already closed - ignore.
            }
        }
        readerJobSnapshot?.cancel()
        loopGuard.reset()
    }

    /**
     * Re-seed the guest from the current Android clipboard. Safe to
     * call on `ON_RESUME` after a foreground return when the listener
     * may have missed changes during the backgrounded window.
     */
    fun reseedFromAndroidClipboard() {
        if (closed) return
        sendAndroidClipboardToGuest()
    }

    private fun sendAndroidClipboardToGuest() {
        val clip = try {
            clipboardManager.primaryClip
        } catch (_: SecurityException) {
            // Some OEM builds throw on background reads even when the
            // platform docs say they return null. Treat as if the clip
            // were unavailable.
            return
        } ?: return
        if (clip.itemCount <= 0) return
        val text = clip.getItemAt(0)?.text?.toString() ?: return
        if (text.isEmpty()) return
        // The wire format caps payloads at 32 KiB UTF-8. UTF-16 length
        // upper-bounds UTF-8 length by 3 (BMP), so this cheap check
        // rejects the obviously-too-long strings without allocating a
        // full UTF-8 copy. The native side enforces the exact cap.
        if (text.length > CLIPBOARD_MAX_TEXT_BYTES) return
        if (!loopGuard.shouldSendAndroidToGuest(text)) return
        loopGuard.recordAndroidToGuest(text)
        input.setClipboardText(text)
    }

    private suspend fun readClipboardPipe(wakeRead: FileDescriptor?) {
        val job = currentCoroutineContext()[Job]
        // Fetch the fd outside the IO loop so we hold a single dup for
        // the bridge's lifetime; each call returns a fresh dup.
        val fd = input.getClipboardPipeFd()
        if (fd < 0) {
            closeWakeRead(wakeRead)
            return
        }

        val pfd = ParcelFileDescriptor.adoptFd(fd)
        try {
            val dataPollFd = StructPollfd().apply {
                this.fd = pfd.fileDescriptor
                events = OsConstants.POLLIN.toShort()
            }
            val wakePollFd = wakeRead?.let {
                StructPollfd().apply {
                    this.fd = it
                    events = OsConstants.POLLIN.toShort()
                }
            }
            val pollFds: Array<StructPollfd> =
                if (wakePollFd != null) arrayOf(dataPollFd, wakePollFd) else arrayOf(dataPollFd)
            while (currentCoroutineContext().isActive) {
                try {
                    dataPollFd.revents = 0.toShort()
                    wakePollFd?.revents = 0.toShort()
                    val ready = Os.poll(pollFds, POLL_SAFETY_TIMEOUT_MS)
                    if (ready <= 0) continue
                    if (wakeSignaled(wakePollFd)) break
                    val revents = dataPollFd.revents.toInt()
                    val hasInput = (revents and OsConstants.POLLIN) != 0
                    val ended = (revents and (OsConstants.POLLERR or
                        OsConstants.POLLHUP or OsConstants.POLLNVAL)) != 0
                    if (!hasInput && ended) break
                    if (!hasInput) continue

                    val text = readClipboardFrame(pfd, dataPollFd, wakePollFd, pollFds) ?: break
                    withContext(Dispatchers.Main) {
                        if (!closed) applyGuestClipboardText(text)
                    }
                } catch (e: ErrnoException) {
                    if (e.errno == OsConstants.EAGAIN ||
                        e.errno == OsConstants.EINTR
                    ) {
                        continue
                    }
                    break
                }
            }
        } finally {
            try {
                pfd.close()
            } catch (_: Exception) {
                // Already closed or invalid - ignore.
            }
            closeWakeRead(wakeRead)
            synchronized(lifecycleLock) {
                if (readerJob === job) {
                    readerJob = null
                }
                if (wakeReadFd === wakeRead) {
                    wakeReadFd = null
                }
            }
        }
    }

    private fun closeWakeRead(wakeRead: FileDescriptor?) {
        wakeRead?.let {
            try {
                Os.close(it)
            } catch (_: ErrnoException) {
                // Already closed or invalid - ignore.
            }
        }
    }

    /**
     * Returns true if the wake pipe signaled cancellation. Any of
     * POLLIN (a stop() write, if we ever switch from close-to-wake) or
     * POLLHUP/POLLERR/POLLNVAL (current close-to-wake behavior) counts.
     */
    private fun wakeSignaled(wakePollFd: StructPollfd?): Boolean {
        if (wakePollFd == null) return false
        val revents = wakePollFd.revents.toInt()
        val signals = OsConstants.POLLIN or OsConstants.POLLHUP or
            OsConstants.POLLERR or OsConstants.POLLNVAL
        return (revents and signals) != 0
    }

    private suspend fun readClipboardFrame(
        pfd: ParcelFileDescriptor,
        dataPollFd: StructPollfd,
        wakePollFd: StructPollfd?,
        pollFds: Array<StructPollfd>,
    ): String? {
        val header = ByteArray(CLIPBOARD_FRAME_HEADER_BYTES)
        if (!readAvailableBytes(pfd, dataPollFd, wakePollFd, pollFds, header, header.size)) return null
        val length = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN).int
        if (length < 0 || length > CLIPBOARD_MAX_TEXT_BYTES) return null
        if (length == 0) {
            // Native side now refuses to enqueue zero-length payloads;
            // treat any that slip through as no-ops rather than wiping
            // the Android clipboard with an empty string.
            return null
        }
        val payload = ByteArray(length)
        if (!readAvailableBytes(pfd, dataPollFd, wakePollFd, pollFds, payload, length)) return null
        return payload.decodeToString()
    }

    private suspend fun readAvailableBytes(
        pfd: ParcelFileDescriptor,
        dataPollFd: StructPollfd,
        wakePollFd: StructPollfd?,
        pollFds: Array<StructPollfd>,
        buffer: ByteArray,
        length: Int,
    ): Boolean {
        var offset = 0
        while (offset < length && currentCoroutineContext().isActive) {
            dataPollFd.revents = 0.toShort()
            wakePollFd?.revents = 0.toShort()
            val ready = try {
                Os.poll(pollFds, POLL_SAFETY_TIMEOUT_MS)
            } catch (e: ErrnoException) {
                if (e.errno == OsConstants.EINTR) continue
                return false
            }
            if (ready <= 0) continue
            if (wakeSignaled(wakePollFd)) return false
            val revents = dataPollFd.revents.toInt()
            val hasInput = (revents and OsConstants.POLLIN) != 0
            val ended = (revents and (OsConstants.POLLERR or
                OsConstants.POLLHUP or OsConstants.POLLNVAL)) != 0
            if (!hasInput && ended) return false
            if (!hasInput) continue

            val bytesRead = try {
                Os.read(pfd.fileDescriptor, buffer, offset, length - offset)
            } catch (e: ErrnoException) {
                if (e.errno == OsConstants.EAGAIN ||
                    e.errno == OsConstants.EINTR
                ) {
                    continue
                }
                return false
            }
            if (bytesRead <= 0) return false
            offset += bytesRead
        }
        return offset == length
    }

    private fun applyGuestClipboardText(text: String) {
        if (text.isEmpty()) return
        if (!loopGuard.shouldApplyGuestToAndroid(text)) return
        loopGuard.recordGuestToAndroid(text)
        val clip = ClipData.newPlainText(clipboardLabel, text)
        markSensitive(clip.description)
        clipboardManager.setPrimaryClip(clip)
    }

    /** Tag guest-originated clips as sensitive on API 33+ so the host
     * paste preview / accessibility surfaces do not display them. Guest
     * selections cross a trust boundary; the safe default is to treat
     * them as if a password manager had set them. */
    private fun markSensitive(description: ClipDescription) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return
        val extras = description.extras ?: PersistableBundle()
        extras.putBoolean(ClipDescription.EXTRA_IS_SENSITIVE, true)
        description.extras = extras
    }

    companion object {
        /**
         * Fallback label used on Android `ClipData` entries created from
         * guest selections when no host label is supplied. Visible in some
         * host UI (system clipboard editor, accessibility surfaces, IME
         * clipboard tab); host apps that want their own branding can
         * pass a label through `CompositorSurface`.
         */
        const val DEFAULT_CLIPBOARD_LABEL: String = "WLDroid"
    }
}
