package com.example.mimusica

import android.content.Context
import android.os.SystemClock
import androidx.media3.common.C
import androidx.media3.common.Format
import androidx.media3.common.MimeTypes
import androidx.media3.exoplayer.audio.AudioSink
import androidx.media3.exoplayer.audio.ForwardingAudioSink
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.max
import kotlin.math.min

/**
 * Elige, pista a pista, entre la salida normal de Android y el flujo USB propio (modo exclusivo).
 * Va entre DspAudioSink y DefaultAudioSink: recibe PCM float ya procesado.
 * Si el modo exclusivo está apagado, o la pista no es compatible (más de 2 canales, frecuencia que el DAC rechaza),
 * todo pasa al DefaultAudioSink como siempre.
 */
class SwitchAudioSink(@Suppress("unused") private val ctx: Context, inner: AudioSink) : ForwardingAudioSink(inner) {
    private companion object { const val IDLE_MS = 60_000L }
    private var usb = false
    private var engineOn = false      // el flujo USB está corriendo
    private var idle = false          // flujo detenido por una pausa larga (el DAC sigue reclamado)
    private var pausedAt = 0L
    private var playing = false
    private var fmt: Format? = null
    private var fmtBuf = 0
    private var fmtCh: IntArray? = null
    private var engineRate = 0
    private var pendingFmt: Format? = null
    private var startUs = 0L
    private var needInit = true
    private var needSync = false
    private var flushIdx = 0L
    private var writtenSince = 0L
    private var ended = false
    private var vol = 1f
    private var curGain = 0f
    private val chunk = 4096
    private val scratch: ByteBuffer = ByteBuffer.allocateDirect(chunk * 2 * 4).order(ByteOrder.nativeOrder())

    override fun setVolume(volume: Float) {
        vol = volume
        super.setVolume(volume)
    }

    private fun formatOk(f: Format) =
        f.sampleMimeType == MimeTypes.AUDIO_RAW && f.pcmEncoding == C.ENCODING_PCM_FLOAT && f.channelCount in 1..2

    private fun framesToUs(frames: Long) = frames * 1_000_000L / max(1, engineRate)
    private fun slack() = engineRate / 1000 + 2
    /** Cuadros escritos que todavía no suenan (descontando lo descartado por un salto). */
    private fun ahead(): Long = NativeUsb.labStreamWritten() - max(NativeUsb.labStreamPlayedIdx(), flushIdx)
    private fun drained() = ahead() <= slack()

    private fun startEngine(rate: Int): Boolean {
        val err = UsbExclusive.startStream(rate, !playing)
        if (err != null) return false
        engineRate = rate
        engineOn = true; idle = false
        pausedAt = SystemClock.elapsedRealtime()
        flushIdx = 0; writtenSince = 0
        needInit = true; needSync = false; ended = false
        curGain = UsbExclusive.gain * vol
        return true
    }

    private fun stopEngine() {
        if (engineOn) UsbExclusive.stopStream()
        engineOn = false; idle = false
        engineRate = 0
    }

    /** En pausa larga: se detiene el flujo (libera el wake lock) y se pide un re-seek para no perder el audio ya encolado. */
    private fun maybeIdle() {
        if (usb && engineOn && !playing && SystemClock.elapsedRealtime() - pausedAt > IDLE_MS) {
            UsbExclusive.logStats("pausa larga: detengo el flujo")
            UsbExclusive.stopStream()
            engineOn = false
            idle = true
            UsbExclusive.reseek()
        }
    }

    private fun wakeFromIdle() {
        if (!idle) return
        if (startEngine(engineRate)) return
        leaveUsb("no pude reanudar el flujo USB")
        fmt?.let { super.configure(it, fmtBuf, fmtCh) }
    }

    /** Sale del modo exclusivo y deja que el DefaultAudioSink siga con la pista actual. */
    private fun leaveUsb(reason: String) {
        UsbExclusive.fallbackNow(reason)
        usb = false
        engineOn = false; idle = false
        pendingFmt = null
        engineRate = 0
    }

    override fun configure(inputFormat: Format, specifiedBufferSize: Int, outputChannels: IntArray?) {
        fmt = inputFormat; fmtBuf = specifiedBufferSize; fmtCh = outputChannels
        if (UsbExclusive.active) {
            if (!formatOk(inputFormat)) {
                if (usb) stopEngine()
                leaveUsb("formato no compatible con el modo exclusivo (${inputFormat.sampleRate} Hz, ${inputFormat.channelCount} canales)")
            } else if (usb) {
                UsbExclusive.logStats("pista nueva ${inputFormat.sampleRate} Hz")
                // misma frecuencia: seguimos sin cortar (pistas seguidas sin pausa); otra frecuencia: primero se vacía lo anterior
                pendingFmt = if (inputFormat.sampleRate == engineRate) null else inputFormat
                return
            } else {
                super.reset()
                if (startEngine(inputFormat.sampleRate)) { usb = true; return }
                leaveUsb("el DAC no aceptó ${inputFormat.sampleRate} Hz")
            }
        } else if (usb) {
            stopEngine()
            usb = false
        }
        super.configure(inputFormat, specifiedBufferSize, outputChannels)
    }

    override fun handleBuffer(buffer: ByteBuffer, presentationTimeUs: Long, encodedAccessUnitCount: Int): Boolean {
        if (!usb) return super.handleBuffer(buffer, presentationTimeUs, encodedAccessUnitCount)
        maybeIdle()
        if (idle) {
            if (playing) wakeFromIdle()
            if (!usb) return super.handleBuffer(buffer, presentationTimeUs, encodedAccessUnitCount)
            if (idle) return false
        }
        val pf = pendingFmt
        if (pf != null) {
            if (!drained()) return false
            stopEngine()
            if (!startEngine(pf.sampleRate)) {
                leaveUsb("el DAC no aceptó ${pf.sampleRate} Hz")
                fmt?.let { super.configure(it, fmtBuf, fmtCh) }
                return super.handleBuffer(buffer, presentationTimeUs, encodedAccessUnitCount)
            }
            pendingFmt = null
        }
        // No acumular más de ~300 ms por delante: el fundido y el ReplayGain se calculan con la posición que suena
        if (ahead() > engineRate * 3L / 10) return false
        val f = fmt ?: return true
        if (needInit) { startUs = max(0L, presentationTimeUs); needInit = false; needSync = false }
        else if (needSync) { startUs = presentationTimeUs - framesToUs(writtenSince); needSync = false }
        ended = false

        val ch = f.channelCount
        val target = UsbExclusive.gain * vol
        val fb = buffer.asFloatBuffer()
        var remaining = fb.remaining() / ch
        var consumed = 0
        val sf = scratch.asFloatBuffer()
        while (remaining > 0) {
            val n = min(remaining, chunk)
            val g0 = curGain
            for (i in 0 until n) {
                val g = g0 + (target - g0) * (i + 1) / n
                val src = (consumed + i) * ch
                if (ch == 2) {
                    sf.put(i * 2, fb.get(src) * g)
                    sf.put(i * 2 + 1, fb.get(src + 1) * g)
                } else {
                    val x = fb.get(src) * g
                    sf.put(i * 2, x)
                    sf.put(i * 2 + 1, x)
                }
            }
            val w = NativeUsb.labStreamWrite(scratch, 0, n)
            if (w < 0) {
                leaveUsb("el flujo USB se detuvo")
                fmt?.let { super.configure(it, fmtBuf, fmtCh) }
                return super.handleBuffer(buffer, presentationTimeUs, encodedAccessUnitCount)
            }
            if (w > 0) {
                consumed += w; remaining -= w; writtenSince += w
                if (w == n) curGain = target
            }
            if (w < n) break
        }
        buffer.position(buffer.position() + consumed * ch * 4)
        return !buffer.hasRemaining()
    }

    override fun handleDiscontinuity() {
        if (usb) needSync = true else super.handleDiscontinuity()
    }

    override fun getCurrentPositionUs(sourceEnded: Boolean): Long {
        if (!usb) return super.getCurrentPositionUs(sourceEnded)
        maybeIdle()
        if (needInit) return AudioSink.CURRENT_POSITION_NOT_SET
        val played = min(max(0L, NativeUsb.labStreamPlayedIdx() - flushIdx), writtenSince)
        return startUs + framesToUs(played)
    }

    override fun play() {
        playing = true
        if (usb && idle) wakeFromIdle()
        if (usb) NativeUsb.labStreamPause(0) else super.play()
    }

    override fun pause() {
        playing = false
        pausedAt = SystemClock.elapsedRealtime()
        if (usb) {
            if (engineOn) { UsbExclusive.logStats("pausa"); NativeUsb.labStreamPause(1) }
        } else super.pause()
    }

    override fun playToEndOfStream() {
        if (usb) ended = true else super.playToEndOfStream()
    }

    override fun isEnded(): Boolean = if (usb) (ended && pendingFmt == null && drained()) else super.isEnded()

    override fun hasPendingData(): Boolean = if (usb) (pendingFmt != null || !drained()) else super.hasPendingData()

    override fun flush() {
        if (usb) {
            UsbExclusive.logStats("salto")
            NativeUsb.labStreamFlush()
            flushIdx = NativeUsb.labStreamWritten()
            writtenSince = 0
            needInit = true; needSync = false; ended = false
        } else {
            super.flush()
        }
        reconcilePath()
    }

    /** Tras un salto: si cambió el interruptor del modo exclusivo, cambiamos de camino aquí. */
    private fun reconcilePath() {
        val f = fmt ?: return
        if (UsbExclusive.active && !usb) {
            if (!formatOk(f)) { leaveUsb("formato no compatible con el modo exclusivo"); return }
            super.reset()
            if (startEngine(f.sampleRate)) usb = true
            else { leaveUsb("el DAC no aceptó ${f.sampleRate} Hz"); super.configure(f, fmtBuf, fmtCh) }
        } else if (!UsbExclusive.active && usb) {
            stopEngine()
            usb = false
            super.configure(f, fmtBuf, fmtCh)
        }
    }

    override fun reset() {
        if (usb) stopEngine()
        usb = false
        pendingFmt = null
        fmt = null
        super.reset()
    }

    override fun release() {
        if (usb) stopEngine()
        usb = false
        super.release()
    }
}
