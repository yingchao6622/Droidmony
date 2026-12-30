package droidmony

/**
 * Bidirectional media volume state machine (Android STREAM_MUSIC <-> HarmonyOS STREAM_MUSIC).
 * Preserves each side's native step precision (e.g. Android 0..150, HarmonyOS 0..15) and uses
 * session/seq/ACK + expected-echo matching instead of fragile wall-clock windows so neither side
 * drifts, bounces, or swallows rapid user reversals.
 *
 * Callers on Android should serialize/coalesce `setStreamVolume` writes and report the current
 * `AudioManager.getStreamVolume` state on observer/broadcast callbacks rather than stale extras.
 * On HarmonyOS, `CHANGED` callbacks triggered by a host write should carry that write's `seq`
 * (`seq > 0`), leaving `seq = 0` for genuine user changes.
 */
class VolumeSync {
    data class Range(val min: Int, val max: Int) {
        init {
            require(max >= min) { "Invalid volume range: $min..$max" }
        }
        val span: Int get() = max - min
    }

    data class ToHarmony(val session: Int, val seq: Int, val value: Int, val mute: Boolean)
    data class ToAndroid(val index: Int, val mute: Boolean)
    data class Result(val toAndroid: ToAndroid? = null, val toHarmony: ToHarmony? = null)
    enum class Kind { READY, ACK, CHANGED, ERROR }

    companion object {
        private const val MAX_PENDING_ANDROID_ECHOES = 8

        /**
         * Proportional half-up integer mapping across differing step counts.
         * Endpoints map accurately; when [mute] is false and [dst] starts at 0 with dst.max > 0,
         * the mapped value is always at least 1 so non-muted input never turns into mute
         * (including mixed non-zero-min ranges like `[1, 15] <-> [0, 15]`).
         */
        fun mapIndex(value: Int, src: Range, dst: Range, mute: Boolean = false): Int {
            val v = value.coerceIn(src.min, src.max)
            if (src.span == 0 || dst.span == 0 || mute) return dst.min
            if (src.min == 0 && v == 0) return dst.min
            if (v == src.max) return dst.max
            if (src.min > 0 && v == src.min) {
                return if (dst.min == 0 && dst.max > 0) 1 else dst.min
            }
            val num = (v - src.min).toLong() * dst.span.toLong()
            val rounded = ((num * 2L + src.span.toLong()) / (src.span.toLong() * 2L)).toInt()
            val out = (dst.min + rounded).coerceIn(dst.min, dst.max)
            return if (dst.min == 0 && dst.max > 0 && out == 0) 1 else out
        }
    }

    private var session = 0
    private var ready = false
    private var fixedVolume = false

    private var androidRange = Range(0, 15)
    private var androidIndex = 0
    private var androidMute = false
    private var hasAndroid = false
    private var lastNonZeroAndroid = -1

    private var harmonyRange = Range(0, 15)
    private var harmonyIndex = 0
    private var harmonyMute = false
    private var hasHarmony = false
    private var lastNonZeroHarmony = -1

    private var lastSentSeq = 0
    private var pendingSeq = 0
    private var pendingHarmonyIndex = 0
    private var pendingHarmonyMute = false

    private val pendingAndroidEchoes = ArrayDeque<ToAndroid>()

    /** Starts a new container session; Android's latest known state is kept so it wins on READY. */
    fun reset(session: Int) {
        this.session = session
        ready = false
        hasHarmony = false
        lastNonZeroHarmony = -1
        pendingSeq = 0
        pendingAndroidEchoes.clear()
    }

    fun onAndroid(index: Int, mute: Boolean, range: Range, fixed: Boolean = false): ToHarmony? {
        return updateAndroid(index, mute, range, fixed, forceSync = false)
    }

    /** Called on container foreground/resume so Android remains authoritative after background changes. */
    fun onResume(index: Int, mute: Boolean, range: Range, fixed: Boolean = false): ToHarmony? {
        pendingAndroidEchoes.clear()
        return updateAndroid(index, mute, range, fixed, forceSync = true)
    }

    private fun updateAndroid(index: Int, mute: Boolean, range: Range, fixed: Boolean, forceSync: Boolean): ToHarmony? {
        fixedVolume = fixed
        val idx = index.coerceIn(range.min, range.max)
        val effMute = mute || (range.min == 0 && idx == 0)
        val rangeChanged = hasAndroid && range != androidRange

        if (fixed) {
            androidRange = range
            androidIndex = idx
            androidMute = effMute
            hasAndroid = true
            pendingAndroidEchoes.clear()
            pendingSeq = 0
            if (rangeChanged) {
                lastNonZeroAndroid = -1
                lastNonZeroHarmony = -1
            }
            if (!effMute && idx > range.min) lastNonZeroAndroid = idx
            return null
        }

        if (!forceSync && !rangeChanged && pendingAndroidEchoes.isNotEmpty()) {
            val match = pendingAndroidEchoes.indexOfFirst { it.index == idx && it.mute == effMute }
            if (match >= 0) {
                repeat(match + 1) { pendingAndroidEchoes.removeFirst() }
                return null
            }
        }
        pendingAndroidEchoes.clear()

        if (!forceSync && hasAndroid && !rangeChanged && idx == androidIndex && effMute == androidMute) {
            return null
        }

        if (rangeChanged) {
            lastNonZeroAndroid = -1
            lastNonZeroHarmony = -1
        }
        androidRange = range
        androidIndex = idx
        androidMute = effMute
        hasAndroid = true
        if (!effMute && idx > range.min) lastNonZeroAndroid = idx

        if (!ready) return null
        return emitToHarmony(idx, effMute)
    }

    private fun emitToHarmony(idx: Int, effMute: Boolean): ToHarmony? {
        val targetH = if (effMute) harmonyRange.min else mapIndex(idx, androidRange, harmonyRange, mute = false)
        if (pendingSeq == 0 && hasHarmony && targetH == harmonyIndex && effMute == harmonyMute) {
            return null
        }
        val seq = ++lastSentSeq
        pendingSeq = seq
        pendingHarmonyIndex = targetH
        pendingHarmonyMute = effMute
        return ToHarmony(session, seq, targetH, effMute)
    }

    fun onHarmony(
        session: Int,
        kind: Kind,
        seq: Int,
        value: Int,
        mute: Boolean,
        range: Range? = null
    ): Result {
        if (session != this.session) return Result()
        if (!ready && kind != Kind.READY) return Result()

        when (kind) {
            Kind.ACK -> {
                if (pendingSeq == 0 || seq != pendingSeq) return Result()
                val hRange = range ?: harmonyRange
                if (hRange != harmonyRange) {
                    harmonyRange = hRange
                    lastNonZeroHarmony = -1
                }
                val hIdx = value.coerceIn(harmonyRange.min, harmonyRange.max)
                val hMute = mute || (harmonyRange.min == 0 && hIdx == 0)
                pendingSeq = 0
                harmonyIndex = hIdx
                harmonyMute = hMute
                hasHarmony = true
                if (!hMute && hIdx > harmonyRange.min) lastNonZeroHarmony = hIdx
                return Result()
            }
            Kind.ERROR -> {
                if (pendingSeq != 0 && seq == pendingSeq) pendingSeq = 0
                return Result()
            }
            Kind.READY -> {
                if (range != null && range != harmonyRange) {
                    harmonyRange = range
                    lastNonZeroHarmony = -1
                }
                val hIdx = value.coerceIn(harmonyRange.min, harmonyRange.max)
                val hMute = mute || (harmonyRange.min == 0 && hIdx == 0)
                harmonyIndex = hIdx
                harmonyMute = hMute
                hasHarmony = true
                if (!hMute && hIdx > harmonyRange.min) lastNonZeroHarmony = hIdx
                ready = true
                pendingSeq = 0
                return if (hasAndroid && !fixedVolume) {
                    Result(toHarmony = emitToHarmony(androidIndex, androidMute))
                } else {
                    Result()
                }
            }
            Kind.CHANGED -> {
                // Tagged echoes (seq > 0) must match the active pending write; stale ones are dropped
                // without touching range or current Android state.
                if (seq > 0) {
                    if (pendingSeq == 0 || seq != pendingSeq) return Result()
                    val hRange = range ?: harmonyRange
                    if (hRange != harmonyRange) {
                        harmonyRange = hRange
                        lastNonZeroHarmony = -1
                    }
                    val hIdx = value.coerceIn(harmonyRange.min, harmonyRange.max)
                    val hMute = mute || (harmonyRange.min == 0 && hIdx == 0)
                    harmonyIndex = hIdx
                    harmonyMute = hMute
                    hasHarmony = true
                    if (!hMute && hIdx > harmonyRange.min) lastNonZeroHarmony = hIdx
                    return Result()
                }

                val hRangeChanged = range != null && range != harmonyRange
                if (range != null && range != harmonyRange) {
                    harmonyRange = range
                    lastNonZeroHarmony = -1
                }
                val hIdx = value.coerceIn(harmonyRange.min, harmonyRange.max)
                val hMute = mute || (harmonyRange.min == 0 && hIdx == 0)

                if (pendingSeq != 0 && hIdx == pendingHarmonyIndex && hMute == pendingHarmonyMute) {
                    harmonyIndex = hIdx
                    harmonyMute = hMute
                    hasHarmony = true
                    if (!hMute && hIdx > harmonyRange.min) lastNonZeroHarmony = hIdx
                    return Result()
                }
                pendingSeq = 0

                if (!hRangeChanged && hasHarmony && hIdx == harmonyIndex && hMute == harmonyMute) {
                    return Result()
                }

                val prevHarmonyNonZero = lastNonZeroHarmony
                harmonyIndex = hIdx
                harmonyMute = hMute
                hasHarmony = true
                if (!hMute && hIdx > harmonyRange.min) lastNonZeroHarmony = hIdx

                if (!hasAndroid || fixedVolume) return Result()

                val targetA = when {
                    hMute -> androidRange.min
                    androidMute &&
                        prevHarmonyNonZero == hIdx &&
                        lastNonZeroAndroid > androidRange.min &&
                        mapIndex(lastNonZeroAndroid, androidRange, harmonyRange, mute = false) == hIdx -> lastNonZeroAndroid
                    else -> mapIndex(hIdx, harmonyRange, androidRange, mute = false)
                }

                val cmd = ToAndroid(targetA, hMute)
                if (pendingAndroidEchoes.size >= MAX_PENDING_ANDROID_ECHOES) {
                    pendingAndroidEchoes.removeFirst()
                }
                pendingAndroidEchoes.addLast(cmd)

                androidIndex = targetA
                androidMute = hMute
                if (!hMute && targetA > androidRange.min) lastNonZeroAndroid = targetA

                return Result(toAndroid = cmd)
            }
        }
    }
}
