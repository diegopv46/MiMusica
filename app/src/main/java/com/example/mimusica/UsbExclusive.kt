package com.example.mimusica

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.media.AudioManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Slider
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import androidx.media3.common.Player
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.roundToInt

/**
 * Modo USB exclusivo: reclama el DAC y le entrega el audio directo (ver SwitchAudioSink).
 * El volumen sigue al del teléfono (curva de auriculares de Android) con un límite de seguridad.
 */
object UsbExclusive {
    var enabled by mutableStateOf(false)
    var working by mutableStateOf(false)
    var status by mutableStateOf("Desactivado")
    var capDb by mutableFloatStateOf(-10f)
    @Volatile var active = false
    @Volatile var gain = 0f

    private var conn: UsbDeviceConnection? = null
    private var claimedName: String? = null
    private var lastVolIdx = -1
    private var wake: PowerManager.WakeLock? = null

    /** Sin AudioTrack activo Android no mantiene la CPU despierta: la mantenemos mientras el flujo USB corre. */
    @Synchronized
    private fun wake(on: Boolean) {
        runCatching {
            if (on) {
                if (wake == null) {
                    val pm = appCtx?.getSystemService(PowerManager::class.java) ?: return
                    wake = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "MiMusica:usb").apply { setReferenceCounted(false) }
                }
                if (wake?.isHeld != true) wake?.acquire()
            } else if (wake?.isHeld == true) {
                wake?.release()
            }
        }
    }
    private var appCtx: Context? = null
    private var receiver: BroadcastReceiver? = null
    private val main = Handler(Looper.getMainLooper())

    fun init(ctx: Context) {
        appCtx = ctx.applicationContext
        capDb = ctx.getSharedPreferences("usb", Context.MODE_PRIVATE).getFloat("capdb", -10f)
    }

    fun setCap(ctx: Context, v: Float) {
        capDb = v
        ctx.getSharedPreferences("usb", Context.MODE_PRIVATE).edit().putFloat("capdb", v).apply()
    }

    /** Curva de volumen de auriculares de Android (porcentaje del índice → dB). */
    private fun curveDb(idx: Int, max: Int): Float {
        if (idx <= 0 || max <= 0) return -120f
        val p = idx * 100f / max
        return when {
            p <= 1f -> -49.5f
            p <= 33f -> -49.5f + (p - 1f) / 32f * 16f
            p <= 66f -> -33.5f + (p - 33f) / 33f * 16.5f
            else -> -17f + (p - 66f) / 34f * 17f
        }
    }

    private fun updateGain() {
        val am = appCtx?.getSystemService(AudioManager::class.java) ?: return
        val idx = am.getStreamVolume(AudioManager.STREAM_MUSIC)
        val mx = am.getStreamMaxVolume(AudioManager.STREAM_MUSIC)
        val db = min(curveDb(idx, mx), capDb)
        gain = if (idx <= 0) 0f else 10.0.pow(db / 20.0).toFloat()
        if (idx != lastVolIdx) {
            lastVolIdx = idx
            SessionLog.add("USB exclusivo: volumen del teléfono %d de %d → %.1f dB (límite %.0f dB)".format(idx, mx, db, capDb))
        }
    }

    private val tick = object : Runnable {
        override fun run() {
            if (!active) return
            updateGain()
            main.postDelayed(this, 100)
        }
    }

    private fun reflush() {
        val p = WidgetUi.live ?: return
        try {
            if (p.mediaItemCount > 0 && p.playbackState != Player.STATE_IDLE && p.playbackState != Player.STATE_ENDED) p.seekTo(p.currentMediaItemIndex, p.currentPosition)
        } catch (_: Exception) {
        }
    }

    fun enable(ctx: Context) {
        if (active || working) return
        val app = ctx.applicationContext
        appCtx = app
        if (UsbLab.connected || UsbLab.claimed || UsbLab.busy) {
            status = "Cierra el Laboratorio USB antes de activar el modo exclusivo."
            return
        }
        if (!NativeUsb.available) {
            status = "La biblioteca nativa no está disponible."
            return
        }
        working = true
        status = "Conectando con el DAC…"
        WidgetUi.live?.pause()
        Thread {
            val r = openAndClaim(app)
            main.post {
                working = false
                if (r.first) activate(app, r.second) else { enabled = false; status = r.second }
            }
        }.start()
    }

    private fun openAndClaim(app: Context): Pair<Boolean, String> {
        val mgr = app.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return false to "Este teléfono no ofrece USB host."
        val dev = mgr.deviceList.values.firstOrNull { d ->
            (0 until d.interfaceCount).any { d.getInterface(it).interfaceClass == UsbConstants.USB_CLASS_AUDIO }
        } ?: return false to "No hay ningún DAC USB de audio conectado."
        if (!mgr.hasPermission(dev)) {
            askPermission(app, mgr, dev) { enable(app) }
            return false to "Esperando el permiso USB: acéptalo y el modo se activará solo."
        }
        val c = mgr.openDevice(dev) ?: return false to "No pude abrir el dispositivo."
        val o = NativeUsb.labOpen(c.fileDescriptor, c.rawDescriptors ?: ByteArray(0))
        if (!o.startsWith("OK")) { c.close(); return false to "No pude leer el DAC: " + o.substringAfter(';', o) }
        val cl = NativeUsb.labClaim()
        if (!cl.startsWith("OK")) { c.close(); return false to "No pude reclamar el DAC: " + cl.substringAfter(';', cl) }
        conn = c
        claimedName = dev.deviceName
        val m = NativeUsb.labMute(-1)
        if (m.startsWith("OK") && m.split(';').drop(1).any { it == "1" }) NativeUsb.labMute(0)
        return true to (dev.productName ?: "DAC USB")
    }

    /** Pide el permiso USB y, cuando el usuario lo concede, continúa sin que tenga que volver a tocar nada. */
    private fun askPermission(app: Context, mgr: UsbManager, dev: UsbDevice, then: () -> Unit) {
        val action = "com.example.mimusica.USB_PERMISSION"
        val rcv = object : BroadcastReceiver() {
            override fun onReceive(c: Context, i: Intent) {
                runCatching { app.unregisterReceiver(this) }
                if (i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) main.post { then() }
                else main.post { status = "Permiso USB denegado." }
            }
        }
        ContextCompat.registerReceiver(app, rcv, IntentFilter(action), ContextCompat.RECEIVER_NOT_EXPORTED)
        val flags = if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0
        mgr.requestPermission(dev, PendingIntent.getBroadcast(app, 0, Intent(action).setPackage(app.packageName), flags))
    }

    /** Devuelve el controlador del sistema a un DAC que quedó sin sonido (p. ej. tras cerrar la app a la fuerza en modo exclusivo). */
    fun recover(ctx: Context) {
        if (active || working) { status = "Desactiva el modo exclusivo antes de recuperar el DAC."; return }
        val app = ctx.applicationContext
        appCtx = app
        if (!NativeUsb.available) { status = "La biblioteca nativa no está disponible."; return }
        working = true
        status = "Recuperando el DAC…"
        Thread {
            val msg = recoverBlocking(app)
            main.post { working = false; status = msg }
        }.start()
    }

    private fun recoverBlocking(app: Context): String {
        val mgr = app.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return "Este teléfono no ofrece USB host."
        val dev = mgr.deviceList.values.firstOrNull { d ->
            (0 until d.interfaceCount).any { d.getInterface(it).interfaceClass == UsbConstants.USB_CLASS_AUDIO }
        } ?: return "No hay ningún DAC USB de audio conectado."
        if (!mgr.hasPermission(dev)) {
            askPermission(app, mgr, dev) { recover(app) }
            return "Esperando el permiso USB: acéptalo y se recuperará solo."
        }
        val c = mgr.openDevice(dev) ?: return "No pude abrir el dispositivo."
        val r = try { NativeUsb.labRecover(c.fileDescriptor) } finally { c.close() }
        val msg = "Recuperar DAC: " + r.substringAfter(';', r)
        SessionLog.add(msg)
        return msg
    }

    fun reseek() { main.post { reflush() } }

    private fun activate(app: Context, name: String) {
        lastVolIdx = -1
        updateGain()
        active = true
        enabled = true
        status = "Activo: $name"
        SessionLog.add("USB exclusivo activado: $name")
        registerDetach(app)
        main.post(tick)
        reflush()
    }

    private fun registerDetach(app: Context) {
        if (receiver != null) return
        val r = object : BroadcastReceiver() {
            @Suppress("DEPRECATION")
            override fun onReceive(c: Context, i: Intent) {
                val d = i.getParcelableExtra<UsbDevice>(UsbManager.EXTRA_DEVICE)
                if (d != null && d.deviceName == claimedName) Thread { fallbackNow("el DAC se desconectó") }.start()
            }
        }
        receiver = r
        ContextCompat.registerReceiver(app, r, IntentFilter(UsbManager.ACTION_USB_DEVICE_DETACHED), ContextCompat.RECEIVER_NOT_EXPORTED)
    }

    fun startStream(rate: Int, paused: Boolean): String? {
        val r = NativeUsb.labStreamStart(rate, 8, 8, 120, if (paused) 1 else 0)
        SessionLog.add("USB exclusivo: flujo a $rate Hz → " + r.substringAfter(';', r))
        if (r.startsWith("OK")) { wake(true); return null }
        return r.substringAfter(';', r)
    }

    fun logStats(tag: String) {
        val s = runCatching { NativeUsb.labStreamStats() }.getOrNull() ?: return
        SessionLog.add("USB exclusivo [$tag] · " + s.substringAfter(';', s))
    }

    fun stopStream() {
        val s = NativeUsb.labStreamStop()
        wake(false)
        SessionLog.add("USB exclusivo: flujo detenido · " + s.substringAfter(';', s))
    }

    /** Sale del modo exclusivo ahora mismo (se puede llamar desde cualquier hilo) y devuelve el DAC al sistema. */
    @Synchronized
    fun fallbackNow(reason: String) {
        if (!active) return
        active = false
        runCatching { NativeUsb.labStreamStop() }.getOrNull()?.let { SessionLog.add("USB exclusivo: estadísticas finales · " + it.substringAfter(';', it)) }
        wake(false)
        runCatching { NativeUsb.labRelease() }
        runCatching { conn?.close() }
        conn = null
        claimedName = null
        receiver?.let { r -> runCatching { appCtx?.unregisterReceiver(r) } }
        receiver = null
        SessionLog.add("USB exclusivo desactivado: $reason")
        main.post {
            enabled = false
            working = false
            status = "Desactivado: $reason"
            WidgetUi.live?.pause()
        }
    }

    /** Lo usa el interruptor: desactiva en segundo plano y fuerza el cambio de camino del reproductor. */
    fun disable() {
        if (!active) { enabled = false; return }
        Thread {
            fallbackNow("desactivado por el usuario")
            main.post { reflush() }
        }.start()
    }

    fun shutdown() {
        fallbackNow("el servicio se detuvo")
    }
}

@Composable
fun UsbExclusiveSection() {
    val ctx = LocalContext.current
    Column(Modifier.padding(vertical = 8.dp)) {
        Text("Modo USB exclusivo (experimental)", style = MaterialTheme.typography.titleMedium)
        Text(
            "Saca el audio directo al DAC con un controlador propio, sin el mezclador de Android: cambia la frecuencia según cada pista (hasta 192 kHz) y el volumen sigue al del teléfono con un límite de seguridad. " +
                "Mientras esté activo, el DAC no está disponible para el sistema: notificaciones y otras apps no sonarán por él. Si la app se cierra de golpe, desconecta y vuelve a conectar el DAC.",
            style = MaterialTheme.typography.bodySmall, modifier = Modifier.padding(vertical = 4.dp)
        )
        Row(verticalAlignment = Alignment.CenterVertically) {
            Switch(
                checked = UsbExclusive.enabled, enabled = !UsbExclusive.working,
                onCheckedChange = { if (it) UsbExclusive.enable(ctx) else UsbExclusive.disable() }
            )
            Text("  " + UsbExclusive.status, style = MaterialTheme.typography.bodySmall)
        }
        Text("Límite de volumen del modo exclusivo: %d dB".format(UsbExclusive.capDb.roundToInt()), modifier = Modifier.padding(top = 6.dp))
        Slider(value = UsbExclusive.capDb, valueRange = -40f..0f, onValueChange = { UsbExclusive.setCap(ctx, it) })
        Text("Con el volumen del teléfono al máximo, el nivel nunca pasará de este límite. Empieza bajo.", style = MaterialTheme.typography.bodySmall)
        OutlinedButton(
            onClick = { UsbExclusive.recover(ctx) }, enabled = !UsbExclusive.working && !UsbExclusive.enabled,
            modifier = Modifier.padding(top = 8.dp)
        ) { Text("Recuperar DAC (si quedó sin sonido)") }
    }
}
