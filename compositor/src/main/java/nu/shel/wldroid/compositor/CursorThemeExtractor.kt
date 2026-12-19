package nu.shel.wldroid.compositor

import android.content.Context
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File

/**
 * Extracts the bundled XCursor theme from assets to a destination directory.
 *
 * The compositor looks for themes in `XCURSOR_PATH`. Pointing that variable at
 * the extracted directory lets `wp_cursor_shape_v1` clients display the full
 * set of cursor shapes (text, pointer, resize, ...).
 */
class CursorThemeExtractor(private val context: Context) {

    companion object {
        private const val ASSET_DIR = "cursors"
        private const val MARKER_FILE = ".extracted"
    }

    /**
     * Extract cursor data to [destDir], returning the absolute path.
     * Idempotent: skips extraction if the marker file already exists.
     */
    suspend fun extract(destDir: String): String = withContext(Dispatchers.IO) {
        val cursorsDir = File(destDir)
        val marker = File(cursorsDir, MARKER_FILE)
        if (marker.exists()) return@withContext cursorsDir.absolutePath

        // Clean any partial previous extraction
        if (cursorsDir.exists()) cursorsDir.deleteRecursively()

        try {
            copyAssetDir(ASSET_DIR, cursorsDir)
            marker.createNewFile()
        } catch (e: Exception) {
            // Do not leave a partially extracted theme behind: the native
            // compositor would otherwise see a directory with missing shapes.
            if (cursorsDir.exists()) cursorsDir.deleteRecursively()
            throw e
        }
        cursorsDir.absolutePath
    }

    /**
     * Check if cursor data has already been extracted to [destDir].
     */
    fun isExtracted(destDir: String): Boolean =
        File(destDir, MARKER_FILE).exists()

    private fun copyAssetDir(assetPath: String, destDir: File) {
        destDir.mkdirs()
        val children = context.assets.list(assetPath) ?: return
        for (child in children) {
            val childPath = "$assetPath/$child"
            val childList = context.assets.list(childPath)
            if (childList != null && childList.isNotEmpty()) {
                copyAssetDir(childPath, File(destDir, child))
            } else {
                context.assets.open(childPath).use { input ->
                    File(destDir, child).outputStream().use { output ->
                        input.copyTo(output)
                    }
                }
            }
        }
    }
}
