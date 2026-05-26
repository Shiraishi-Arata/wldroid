package nu.shel.wldroid.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.os.ParcelFileDescriptor
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import android.system.StructPollfd
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import nu.shel.wldroid.compositor.CompositorInput

internal const val CLIPBOARD_MAX_TEXT_BYTES = 32 * 1024
private const val CLIPBOARD_FRAME_HEADER_BYTES = 4

internal class ClipboardBridgeLoopGuard {
    private var lastGuestToAndroid: String? = null
    private var lastAndroidToGuest: String? = null

    fun recordGuestToAndroid(text: String) {
        lastGuestToAndroid = text
    }

    fun recordAndroidToGuest(text: String) {
        lastAndroidToGuest = text
    }

    fun shouldSendAndroidToGuest(text: String): Boolean {
        if (lastGuestToAndroid == text) {
            lastGuestToAndroid = null
            return false
        }
        return true
    }

    fun shouldApplyGuestToAndroid(text: String): Boolean {
        if (lastAndroidToGuest == text) {
            lastAndroidToGuest = null
            return false
        }
        return true
    }
}

internal class AndroidClipboardBridge(
    private val clipboardManager: ClipboardManager,
    private val input: CompositorInput,
    private val scope: CoroutineScope,
    private val loopGuard: ClipboardBridgeLoopGuard = ClipboardBridgeLoopGuard(),
) {
    private val lock = Any()
    private var readerJob: Job? = null
    private var listener: ClipboardManager.OnPrimaryClipChangedListener? = null

    fun start() {
        synchronized(lock) {
            if (listener == null) {
                startAndroidListener()
            }
            if (readerJob == null) {
                val job = scope.launch(Dispatchers.IO, start = CoroutineStart.LAZY) {
                    readClipboardPipe()
                }
                readerJob = job
                job.start()
            }
            input.setAndroidClipboardBridgeEnabled(true)
            seedGuestFromAndroidClipboard()
        }
    }

    fun stop() {
        synchronized(lock) {
            if (readerJob == null && listener == null) return

            input.setAndroidClipboardBridgeEnabled(false)
            readerJob?.cancel()
            readerJob = null
            listener?.let { clipboardManager.removePrimaryClipChangedListener(it) }
            listener = null
        }
    }

    private fun startAndroidListener() {
        val clipboardListener = ClipboardManager.OnPrimaryClipChangedListener {
            sendAndroidClipboardToGuest()
        }
        listener = clipboardListener
        clipboardManager.addPrimaryClipChangedListener(clipboardListener)
    }

    private fun seedGuestFromAndroidClipboard() {
        sendAndroidClipboardToGuest()
    }

    private fun sendAndroidClipboardToGuest() {
        val text = clipboardManager.primaryClip
            ?.takeIf { it.itemCount > 0 }
            ?.getItemAt(0)
            ?.text
            ?.toString()
            ?: return
        if (text.toByteArray(Charsets.UTF_8).size > CLIPBOARD_MAX_TEXT_BYTES) {
            return
        }
        if (!loopGuard.shouldSendAndroidToGuest(text)) {
            return
        }
        loopGuard.recordAndroidToGuest(text)
        input.setClipboardText(text)
    }

    private suspend fun readClipboardPipe() {
        val job = currentCoroutineContext()[Job]
        var pfd: ParcelFileDescriptor? = null
        try {
            val fd = input.getClipboardPipeFd()
            if (fd < 0) return

            val pipe = ParcelFileDescriptor.adoptFd(fd)
            pfd = pipe
            val pollFd = StructPollfd().apply {
                this.fd = pipe.fileDescriptor
                events = OsConstants.POLLIN.toShort()
            }
            while (currentCoroutineContext().isActive) {
                try {
                    pollFd.revents = 0.toShort()
                    val ready = Os.poll(arrayOf(pollFd), 250)
                    if (ready <= 0) continue

                    val revents = pollFd.revents.toInt()
                    val hasInput = (revents and OsConstants.POLLIN) != 0
                    if (!hasInput &&
                        (revents and (OsConstants.POLLERR or OsConstants.POLLHUP or OsConstants.POLLNVAL)) != 0
                    ) {
                        break
                    }
                    if (!hasInput) continue

                    val text = readClipboardFrame(pipe) ?: break
                    withContext(Dispatchers.Main) {
                        applyGuestClipboardText(text)
                    }
                } catch (e: ErrnoException) {
                    if (e.errno == OsConstants.EAGAIN || e.errno == OsConstants.EINTR) {
                        continue
                    }
                    break
                }
            }
        } finally {
            try {
                pfd?.close()
            } catch (_: Exception) {
            }
            synchronized(lock) {
                if (readerJob === job) {
                    readerJob = null
                }
            }
        }
    }

    private suspend fun readClipboardFrame(pfd: ParcelFileDescriptor): String? {
        val buffer = ByteArray(CLIPBOARD_FRAME_HEADER_BYTES)
        if (!readAvailableBytes(pfd, buffer, buffer.size)) return null
        val length = decodeLittleEndianInt(buffer)
        if (length < 0 || length > CLIPBOARD_MAX_TEXT_BYTES) return null

        val payload = ByteArray(length)
        if (length > 0 && !readAvailableBytes(pfd, payload, length)) return null
        return payload.toString(Charsets.UTF_8)
    }

    private fun decodeLittleEndianInt(bytes: ByteArray): Int {
        return (bytes[0].toInt() and 0xff) or
            ((bytes[1].toInt() and 0xff) shl 8) or
            ((bytes[2].toInt() and 0xff) shl 16) or
            ((bytes[3].toInt() and 0xff) shl 24)
    }

    private suspend fun readAvailableBytes(
        pfd: ParcelFileDescriptor,
        buffer: ByteArray,
        length: Int,
    ): Boolean {
        var offset = 0
        while (offset < length && currentCoroutineContext().isActive) {
            val pollFd = StructPollfd().apply {
                fd = pfd.fileDescriptor
                events = OsConstants.POLLIN.toShort()
            }
            val ready = try {
                Os.poll(arrayOf(pollFd), 250)
            } catch (e: ErrnoException) {
                if (e.errno == OsConstants.EINTR) {
                    continue
                }
                return false
            }
            if (ready <= 0) continue
            val revents = pollFd.revents.toInt()
            val hasInput = (revents and OsConstants.POLLIN) != 0
            if (!hasInput &&
                (revents and (OsConstants.POLLERR or OsConstants.POLLHUP or OsConstants.POLLNVAL)) != 0
            ) {
                return false
            }
            if (!hasInput) continue

            val bytesRead = try {
                Os.read(pfd.fileDescriptor, buffer, offset, length - offset)
            } catch (e: ErrnoException) {
                if (e.errno == OsConstants.EAGAIN || e.errno == OsConstants.EINTR) {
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
        if (!loopGuard.shouldApplyGuestToAndroid(text)) {
            return
        }
        loopGuard.recordGuestToAndroid(text)
        clipboardManager.setPrimaryClip(ClipData.newPlainText("WLDroid", text))
    }
}
