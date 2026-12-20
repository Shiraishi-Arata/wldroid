package nu.shel.wldroid.compositor

import android.system.Os
import android.view.Surface
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

/**
 * High-level compositor session manager with observable state.
 */
class CompositorSession(private val config: CompositorConfig) {
    private val server = CompositorServer()

    private val _state = MutableStateFlow(CompositorState.IDLE)
    val state: StateFlow<CompositorState> = _state.asStateFlow()

    private val _clientCount = MutableStateFlow(0)
    val clientCount: StateFlow<Int> = _clientCount.asStateFlow()

    private val _socketPath = MutableStateFlow<String?>(null)
    val socketPath: StateFlow<String?> = _socketPath.asStateFlow()

    /**
     * The XWayland X11 DISPLAY name (e.g. ":0"), or null if XWayland is
     * disabled, failed to start, or not compiled into the native library.
     * Updated after [start] completes.
     */
    private val _xwaylandDisplay = MutableStateFlow<String?>(null)
    val xwaylandDisplay: StateFlow<String?> = _xwaylandDisplay.asStateFlow()

    /** Guard to prevent double-stop (matches original CompositorActivity pattern). */
    private val stopRequested = AtomicBoolean(false)

    /** Cached runtime directory so cleanupOnStop() can remove stale sockets. */
    private var runtimeDir: File? = null

    fun start(surface: Surface) {
        val current = _state.value
        if (current == CompositorState.STARTING || current == CompositorState.RUNNING) {
            throw IllegalStateException(
                "Cannot start compositor while in state $current"
            )
        }

        stopRequested.set(false)
        _state.value = CompositorState.STARTING
        try {
            // Set AHB_REGISTRY_SOCKET env var so the native compositor can open the
            // Unix socket for AHardwareBuffer handle sharing with the VirGL server.
            if (config.ahbRegistrySocketPath.isNotEmpty()) {
                Os.setenv("AHB_REGISTRY_SOCKET", config.ahbRegistrySocketPath, true)
            }

            // Configure XWayland environment variables.
            // When enabled, validate the wrapper path and set the env vars that
            // wlroots reads to locate the Xwayland binary and its temp directory.
            // When disabled, unset any stale env vars from a previous session in
            // the same process to avoid confusing debugging or future code that
            // might inspect these variables.
            if (config.xwaylandEnabled && config.xwaylandBinaryPath.isNotEmpty()) {
                config.validate()
                Os.setenv("WLR_XWAYLAND", config.xwaylandBinaryPath, true)
            } else {
                try { Os.unsetenv("WLR_XWAYLAND") } catch (_: Exception) {}
            }

            if (config.xwaylandTmpDir.isNotEmpty()) {
                Os.setenv("WLR_XWAYLAND_TMPDIR", config.xwaylandTmpDir, true)
            } else {
                try { Os.unsetenv("WLR_XWAYLAND_TMPDIR") } catch (_: Exception) {}
            }

            // Point wlroots at the bundled XCursor theme once it has been
            // extracted to the app cache. Without it only the small built-in
            // fallback set is available and many cursor shapes stay as arrows.
            if (config.cacheDir.isNotEmpty()) {
                val cursorThemeDir = File(config.cacheDir, "cursors")
                if (File(cursorThemeDir, ".extracted").isFile &&
                    File(cursorThemeDir, "Adwaita/cursors/default").isFile
                ) {
                    Os.setenv("XCURSOR_PATH", cursorThemeDir.absolutePath, true)
                }
            }

            // Create a dedicated wayland-runtime subdirectory and clean stale sockets.
            val dir = File(config.cacheDir, "wayland-runtime")
            dir.mkdirs()
            cleanStaleWaylandFiles(dir)
            runtimeDir = dir

            server.nativeStartCompositor(surface, dir.absolutePath, config.xkbBasePath, config.xwaylandEnabled)

            val socketName = server.nativeGetSocketName()
            if (socketName == null) {
                _state.value = CompositorState.ERROR
                throw IllegalStateException(
                    "Compositor started but nativeGetSocketName() returned null — " +
                        "the compositor may have failed internally"
                )
            }

            _state.value = CompositorState.RUNNING
            _socketPath.value = socketName
            _xwaylandDisplay.value = server.nativeGetXWaylandDisplay()
        } catch (e: Exception) {
            if (_state.value != CompositorState.ERROR) {
                _state.value = CompositorState.ERROR
            }
            throw e
        }
    }

    /**
     * Remove stale `wayland-*` socket and lock files left over from previous
     * crashes to avoid "address already in use" errors.
     */
    /**
     * Remove stale `wayland-*` socket and lock files left over from previous
     * crashes to avoid "address already in use" errors.
     *
     * A socket that still accepts connections belongs to a live compositor
     * (for example the long-lived Wayland session host, which outlives this
     * process) and is never removed together with its lock file.
     */
    private fun cleanStaleWaylandFiles(dir: File) {
        val files = dir.listFiles() ?: return
        val live = files.filter { isLiveWaylandSocket(it) }.map { it.name.removeSuffix(".lock") }.toSet()
        files.filter { it.name.startsWith("wayland-") }.forEach { file ->
            if (file.name.removeSuffix(".lock") !in live) file.delete()
        }
    }

    private fun isLiveWaylandSocket(file: File): Boolean {
        if (!file.name.startsWith("wayland-") || file.name.endsWith(".lock")) return false
        return try {
            android.net.LocalSocket().use { socket ->
                socket.connect(android.net.LocalSocketAddress(
                    file.absolutePath, android.net.LocalSocketAddress.Namespace.FILESYSTEM))
            }
            true
        } catch (_: Exception) {
            false
        }
    }

    /** Reset observable state and remove this compositor's socket files after it stops. */
    private fun cleanupOnStop() {
        _socketPath.value = null
        _xwaylandDisplay.value = null
        // The live-socket guard is for startup: a socket still accepting
        // connections then belongs to another compositor. Here the files are
        // ours and must go even if the listener has not closed yet.
        runtimeDir?.listFiles()?.filter { it.name.startsWith("wayland-") }?.forEach { it.delete() }
    }

    fun pause() {
        if (_state.value != CompositorState.RUNNING) return
        _state.value = CompositorState.PAUSED
        server.nativePauseCompositor()
    }

    fun resume(surface: Surface) {
        if (_state.value != CompositorState.PAUSED) return
        server.nativeResumeCompositor(surface)
        _state.value = CompositorState.RUNNING
    }

    /**
     * Stop the compositor synchronously (blocks until the event-loop thread
     * exits and resources are destroyed).  Safe to call multiple times —
     * subsequent calls are no-ops.
     */
    fun stop() {
        if (!stopRequested.compareAndSet(false, true)) return
        _state.value = CompositorState.STOPPING
        try {
            server.nativeStopCompositor()
        } finally {
            cleanupOnStop()
            _state.value = CompositorState.STOPPED
        }
    }

    /**
     * Request compositor shutdown on a background thread so the caller
     * (typically the `surfaceDestroyed` callback) is not blocked.
     *
     * This avoids a SIGSEGV on Mali GPUs where destroying the EGL context
     * inside the `surfaceDestroyed` stack frame causes a NULL-pointer
     * dereference in the driver — the native window is still being torn
     * down on the UI thread at that point.  Running the shutdown on a
     * separate thread lets Android finish the surface teardown first.
     */
    fun stopAsync() {
        if (!stopRequested.compareAndSet(false, true)) return
        _state.value = CompositorState.STOPPING
        Thread {
            try {
                server.nativeStopCompositor()
            } finally {
                cleanupOnStop()
                _state.value = CompositorState.STOPPED
            }
        }.start()
    }

    /**
     * Poll the native compositor for the current Wayland client count,
     * updating the [clientCount] StateFlow.
     *
     * Safe to call after the compositor has stopped — returns 0 when the
     * native server is no longer running.
     */
    fun refreshClientCount() {
        _clientCount.value = server.nativeGetClientCount()
    }

    /**
     * Poll the native compositor for the current Wayland client count,
     * updating the [clientCount] StateFlow and returning the new value.
     *
     * This is a convenience over calling [refreshClientCount] followed by
     * reading [clientCount].value — it avoids the two-step pattern that
     * could break if refreshClientCount were ever made asynchronous.
     *
     * Safe to call after the compositor has stopped — returns 0 when the
     * native server is no longer running.
     */
    fun readClientCount(): Int {
        val count = server.nativeGetClientCount()
        _clientCount.value = count
        return count
    }

    fun resizeOutput(width: Int, height: Int) {
        server.nativeResizeOutput(width, height)
    }

    fun startTestClient() {
        server.nativeStartTestClient()
    }

    // Input and clipboard forwarding (delegate to server)
    val input: CompositorInput = CompositorInput(server)
    val clipboard: CompositorClipboard = CompositorClipboard(server)
}
