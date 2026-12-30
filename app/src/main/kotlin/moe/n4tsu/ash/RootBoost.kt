package moe.n4tsu.ash

import android.content.Context
import android.os.SystemClock
import android.util.Log
import droidmony.Settings
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader
import java.io.OutputStream
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

/** Optional root-assisted performance & background-freeze helper (native/boost.cc -> libboost.so). */
object RootBoost {
    private const val TAG = "msh.root"
    // Android package install paths contain '~' and '=' (e.g. /data/app/~~abc==/moe.n4tsu.ash-xyz==/lib/arm64/libboost.so)
    private val SAFE_PATH = Regex("^[A-Za-z0-9._/~=-]+$")
    private val exec = Executors.newSingleThreadExecutor { r ->
        Thread(r, "msh-root-boost").apply { isDaemon = true }
    }

    private val lock = Any()
    private var proc: Process? = null
    private var out: OutputStream? = null
    @Volatile private var failed = false
    @Volatile private var ready = false
    @Volatile private var stoppingGlobal = false
    @Volatile private var lastTouchDown = false
    @Volatile private var lastTouchMs = 0L
    @Volatile private var unfreezeLatch: CountDownLatch? = null
    @Volatile private var unfreezeOk = false

    @JvmStatic fun probeRoot(): Boolean {
        var p: Process? = null
        return try {
            p = ProcessBuilder("su", "-c", "id -u").redirectErrorStream(true).start()
            val text = p.inputStream.bufferedReader().use { it.readText() }.trim()
            if (!p.waitFor(3, TimeUnit.SECONDS)) {
                p.destroyForcibly()
                false
            } else {
                p.exitValue() == 0 && text == "0"
            }
        } catch (t: Throwable) {
            Log.w(TAG, "probeRoot: $t")
            false
        } finally {
            p?.destroy()
        }
    }

    private fun ensureStarted(ctx: Context): Boolean {
        synchronized(lock) {
            val cur = proc
            if (cur != null && cur.isAlive) return true
            if (failed || stoppingGlobal) return false
            val app = Store.app(ctx)
            if (!app.on(Settings.ROOT_BOOST)) return false

            val libDir = try { File(ctx.applicationInfo.nativeLibraryDir).canonicalPath } catch (_: Throwable) { return false }
            val bin = File(ctx.applicationInfo.nativeLibraryDir, "libboost.so")
            val path = try { bin.canonicalPath } catch (_: Throwable) { return false }
            if (!bin.isFile || !path.startsWith("$libDir/") || !SAFE_PATH.matches(path)) {
                Log.w(TAG, "invalid helper path: $path")
                failed = true
                return false
            }

            val uid = android.os.Process.myUid()
            val pid = android.os.Process.myPid()
            return try {
                val p = ProcessBuilder("su", "-c", "exec '$path' $uid $pid")
                    .redirectErrorStream(false)
                    .start()
                proc = p
                out = p.outputStream
                ready = false
                Thread({
                    try {
                        BufferedReader(InputStreamReader(p.inputStream)).use { r ->
                            var line: String?
                            while (r.readLine().also { line = it } != null) {
                                when (line) {
                                    "READY" -> ready = true
                                    "OK" -> {
                                        unfreezeOk = true
                                        unfreezeLatch?.countDown()
                                    }
                                    "RETRY" -> {
                                        unfreezeOk = false
                                        unfreezeLatch?.countDown()
                                    }
                                }
                            }
                        }
                    } catch (_: Throwable) {
                    } finally {
                        synchronized(lock) {
                            if (proc === p) {
                                proc = null
                                out = null
                                ready = false
                            }
                        }
                        unfreezeLatch?.countDown()
                    }
                }, "msh-root-read").apply { isDaemon = true; start() }
                true
            } catch (t: Throwable) {
                Log.w(TAG, "start helper failed: $t")
                failed = true
                false
            }
        }
    }

    private fun send(line: String) {
        synchronized(lock) {
            val o = out ?: return
            try {
                o.write(line.toByteArray(Charsets.UTF_8))
                o.flush()
            } catch (_: Throwable) {
                // Close stdin gracefully so helper exits and cleans up rather than SIGKILLing it
                try { o.close() } catch (_: Throwable) { }
                proc = null
                out = null
                ready = false
            }
        }
    }

    /** Re-reads app settings file from disk (cross-process safe with :home SettingsPage). */
    @JvmStatic fun syncState(ctx: Context, seen: Boolean, inPip: Boolean, miniActive: Boolean, stopping: Boolean) {
        val appCtx = ctx.applicationContext ?: ctx
        if (stopping) stoppingGlobal = true
        exec.execute {
            val app = Store.app(appCtx)
            if (!app.on(Settings.ROOT_BOOST)) {
                stopLocked()
                return@execute
            }
            if (stopping || stoppingGlobal) {
                send("bg 0\n")
                return@execute
            }
            val active = seen || inPip || miniActive
            if (active) {
                if (ensureStarted(appCtx)) send("fg\n")
            } else {
                val cur = synchronized(lock) { proc }
                if (cur != null && cur.isAlive) {
                    val freeze = app.on(Settings.ROOT_FREEZE)
                    val reclaim = app.on(Settings.ROOT_RECLAIM)
                    send("bg ${if (freeze) 1 else 0} ${if (reclaim) 1 else 0}\n")
                }
            }
        }
    }

    @JvmStatic fun touch(down: Boolean) {
        val now = SystemClock.uptimeMillis()
        if (down) {
            if (lastTouchDown && now - lastTouchMs < 120L) return
            lastTouchDown = true
            lastTouchMs = now
            exec.execute { send("touch 1\n") }
        } else if (lastTouchDown) {
            lastTouchDown = false
            exec.execute { send("touch 0\n") }
        }
    }

    /** Marks process as shutting down, cancels pending freeze, and waits for unfreeze ACK. */
    @JvmStatic fun syncUnfreeze(): Boolean {
        stoppingGlobal = true
        val latch = CountDownLatch(1)
        val hasProc: Boolean
        synchronized(lock) {
            val cur = proc
            hasProc = cur != null && cur.isAlive && out != null
            if (hasProc) {
                unfreezeOk = false
                unfreezeLatch = latch
            }
        }
        if (!hasProc) return true
        exec.execute { send("unfreeze\n") }
        val completed = try {
            latch.await(1500, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            false
        } finally {
            if (unfreezeLatch === latch) unfreezeLatch = null
        }
        return completed && unfreezeOk
    }

    private fun stopLocked() {
        val p: Process?
        synchronized(lock) {
            p = proc
            if (p != null) {
                try {
                    out?.write("quit\n".toByteArray(Charsets.UTF_8))
                    out?.flush()
                    out?.close()
                } catch (_: Throwable) { }
            }
            proc = null
            out = null
            ready = false
        }
        if (p != null) {
            // Allow helper ample time to unfreeze, restore GPU, and restore threads via quit/EOF.
            // Use graceful destroy() (SIGTERM) — never destroyForcibly() (SIGKILL) which skips cleanup.
            try {
                if (!p.waitFor(2000, TimeUnit.MILLISECONDS)) {
                    p.destroy()
                    p.waitFor(1000, TimeUnit.MILLISECONDS)
                }
            } catch (_: Throwable) {
                p.destroy()
            }
        }
    }

    @JvmStatic fun resetFailure() {
        failed = false
        stoppingGlobal = false
    }

    @Volatile private var lastBoostOn: Boolean? = null
    @Volatile private var lastFreezeOn: Boolean? = null
    @Volatile private var lastReclaimOn: Boolean? = null

    /** Called from Main.java's loop (~700ms) so toggles changed in :home SettingsPage take effect immediately. */
    @JvmStatic fun pollConfig(ctx: Context, seen: Boolean, inPip: Boolean, miniActive: Boolean) {
        val app = Store.app(ctx)
        val b = app.on(Settings.ROOT_BOOST)
        val f = app.on(Settings.ROOT_FREEZE)
        val r = app.on(Settings.ROOT_RECLAIM)
        if (lastBoostOn == b && lastFreezeOn == f && lastReclaimOn == r) return
        lastBoostOn = b
        lastFreezeOn = f
        lastReclaimOn = r
        if (b) resetFailure()
        syncState(ctx, seen, inPip, miniActive, false)
    }

    @JvmStatic fun stop() {
        stoppingGlobal = true
        exec.execute { stopLocked() }
    }
}
