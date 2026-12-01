package com.example.mimusica

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.media.AudioManager
import android.os.Build
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.ArrowBack
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sin

/** Pruebas del controlador USB propio. Cada paso es un botón aparte y solo se habilita si el anterior salió bien. */
object UsbLab {
    var connected by mutableStateOf(false)
    var claimed by mutableStateOf(false)
    var busy by mutableStateOf(false)
    var hasVol by mutableStateOf(false)
    var volMinDb by mutableFloatStateOf(0f)
    var volMaxDb by mutableFloatStateOf(0f)
    var volStartDb by mutableFloatStateOf(0f)
    var volDb by mutableFloatStateOf(0f)
    var allowMax by mutableStateOf(false)
    var muted by mutableStateOf(false)
    var toneDb by mutableFloatStateOf(-36f)
    var streaming by mutableStateOf(false)
    var streamRate by mutableIntStateOf(48000)
    @Volatile private var cancelFlag = false

    fun cancelStream() { cancelFlag = true }
    var log by mutableStateOf("")
    private var conn: UsbDeviceConnection? = null

    private fun add(msg: String) { log += msg + "\n" }
    private fun ok(r: String) = r.startsWith("OK")
    private fun text(r: String) = r.substringAfter(';', r)

    fun clearLog() { log = "" }

    private fun doConnect(ctx: Context): Pair<Boolean, String> {
        if (!NativeUsb.available) return false to "La biblioteca nativa no está disponible."
        val usbMgr = ctx.getSystemService(Context.USB_SERVICE) as? UsbManager
            ?: return false to "Este teléfono no ofrece USB host."
        val dev = usbMgr.deviceList.values.firstOrNull { d ->
            (0 until d.interfaceCount).any { d.getInterface(it).interfaceClass == UsbConstants.USB_CLASS_AUDIO }
        } ?: return false to "No hay ningún dispositivo USB de audio conectado."
        if (!usbMgr.hasPermission(dev)) {
            val flags = if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0
            usbMgr.requestPermission(
                dev, PendingIntent.getBroadcast(ctx, 0, Intent("com.example.mimusica.USB_PERMISSION").setPackage(ctx.packageName), flags)
            )
            return false to "Falta el permiso USB. Acéptalo y vuelve a tocar «Conectar»."
        }
        conn?.close()
        val c = usbMgr.openDevice(dev) ?: return false to "No pude abrir el dispositivo."
        val r = NativeUsb.labOpen(c.fileDescriptor, c.rawDescriptors ?: ByteArray(0))
        if (!ok(r)) { c.close(); conn = null; return false to "${dev.productName ?: "DAC"}: " + text(r) }
        conn = c
        return true to "${dev.productName ?: "DAC"} listo. " + text(r)
    }

    suspend fun connect(ctx: Context) {
        if (UsbExclusive.active || UsbExclusive.working) {
            add("El modo USB exclusivo está activo: desactívalo antes de usar el laboratorio.")
            return
        }
        busy = true
        add("— 1. Conectar —")
        val (good, msg) = withContext(Dispatchers.IO) { doConnect(ctx) }
        connected = good
        add(msg)
        busy = false
    }

    suspend fun claim() {
        busy = true
        add("— 2. Reclamar el DAC —")
        WidgetUi.live?.pause()
        val r = withContext(Dispatchers.IO) { NativeUsb.labClaim() }
        claimed = ok(r)
        add(text(r))
        busy = false
    }

    suspend fun readVolume(ctx: Context) {
        busy = true
        add("— 3. Leer volumen —")
        (ctx.getSystemService(Context.AUDIO_SERVICE) as? AudioManager)?.let {
            add("Volumen del teléfono ahora: ${it.getStreamVolume(AudioManager.STREAM_MUSIC)} de ${it.getStreamMaxVolume(AudioManager.STREAM_MUSIC)}")
        }
        val r = withContext(Dispatchers.IO) { NativeUsb.labVolume() }
        if (ok(r)) {
            val p = r.split(';')
            val cur = p[1].toInt()
            val mn = p[2].toInt()
            val mx = p[3].toInt()
            volMinDb = mn / 256f
            volMaxDb = mx / 256f
            volDb = cur / 256f
            if (!hasVol) volStartDb = volDb
            hasVol = true
            add("Volumen actual %.1f dB. Rango del DAC: %.1f a %.1f dB (canal %s).".format(volDb, volMinDb, volMaxDb, p.getOrNull(5) ?: "?"))
        } else {
            add("No pude leer el volumen: " + text(r))
        }
        val m = withContext(Dispatchers.IO) { NativeUsb.labMute(-1) }
        if (ok(m)) {
            val p = m.split(';').drop(1)
            muted = p.any { it == "1" }
            add("Silencio (mute) del DAC, canales 0/1/2: " + p.joinToString(" ") + (if (muted) "  → ACTIVADO" else "  → desactivado") + "  (x = sin control)")
        } else {
            add("Silencio: " + text(m))
        }
        busy = false
    }

    suspend fun unmute() {
        busy = true
        add("— Quitar silencio del DAC —")
        val m = withContext(Dispatchers.IO) { NativeUsb.labMute(0) }
        if (ok(m)) {
            val p = m.split(';').drop(1)
            muted = p.any { it == "1" }
            add("Silencio ahora: " + p.joinToString(" ") + (if (muted) "  → sigue activado" else "  → desactivado"))
        } else add("No pude: " + text(m))
        busy = false
    }

    suspend fun applyVolume() {
        val cap = if (allowMax) volMaxDb else volStartDb
        val target = volDb.coerceIn(volMinDb, maxOf(cap, volMinDb))
        volDb = target
        val r = withContext(Dispatchers.IO) { NativeUsb.labSetVolume((target * 256f).roundToInt()) }
        add(if (ok(r)) "Volumen fijado a %.1f dB (%s).".format(target, text(r)) else "No pude fijar el volumen: " + text(r))
    }

    suspend fun tone(urbMs: Int, nUrb: Int) {
        busy = true
        add("— 4. Tono de prueba (3 s, 48 kHz, %d dBFS; URB %d ms x %d) —".format(toneDb.roundToInt(), urbMs, nUrb))
        val r = withContext(Dispatchers.IO) {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO)
            try { NativeUsb.labTone(48000, 3000, toneDb.roundToInt(), urbMs, nUrb, 0, 0) }
            finally { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DEFAULT) }
        }
        add((if (ok(r)) "Terminó: " else "Falló: ") + text(r))
        busy = false
    }

    suspend fun sweep() {
        busy = true
        add("— 4d. Barrido automático (unos 50 s; oirás tonos suaves) —")
        val r = withContext(Dispatchers.IO) {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO)
            try { NativeUsb.labSweep(48000, 6000, toneDb.roundToInt()) }
            finally { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DEFAULT) }
        }
        add(text(r))
        busy = false
    }

    suspend fun streamTest(seconds: Int) {
        busy = true
        streaming = true
        cancelFlag = false
        add("— Flujo continuo: %d Hz, %d s, %d dBFS (izquierdo 440 Hz, derecho 660 Hz) —".format(streamRate, seconds, toneDb.roundToInt()))
        val res = withContext(Dispatchers.IO) {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO)
            try { runStream(streamRate, seconds) }
            finally { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DEFAULT) }
        }
        add(res)
        streaming = false
        busy = false
    }

    private fun runStream(rate: Int, seconds: Int): String {
        val start = NativeUsb.labStreamStart(rate, 16, 8, 150, 0)
        if (!ok(start)) return "No arrancó: " + text(start)
        val out = StringBuilder(text(start)).append('\n')
        val block = rate / 100
        val bb = ByteBuffer.allocateDirect(block * 2 * 4).order(ByteOrder.nativeOrder())
        val fb = bb.asFloatBuffer()
        val amp = 10.0.pow(toneDb / 20.0)
        val total = rate.toLong() * seconds
        val fade = rate * 0.3
        val w1 = 2 * PI * 440.0 / rate
        val w2 = 2 * PI * 660.0 / rate
        var p1 = 0.0
        var p2 = 0.0
        var produced = 0L
        var aborted: String? = null
        val t0 = System.nanoTime()
        loop@ while (produced < total) {
            if (cancelFlag) { aborted = "cancelado por el usuario"; break }
            for (i in 0 until block) {
                val pos = produced + i
                var env = 1.0
                if (pos < fade) env = pos / fade
                val left = (total - pos).toDouble()
                if (left < fade) env = minOf(env, maxOf(left, 0.0) / fade)
                fb.put(i * 2, (amp * env * sin(p1)).toFloat())
                fb.put(i * 2 + 1, (amp * env * sin(p2)).toFloat())
                p1 += w1; if (p1 > 2 * PI) p1 -= 2 * PI
                p2 += w2; if (p2 > 2 * PI) p2 -= 2 * PI
            }
            var done = 0
            while (done < block) {
                val n = NativeUsb.labStreamWrite(bb, done, block - done)
                if (n < 0) { aborted = "el flujo se detuvo (código $n)"; break@loop }
                if (n == 0) Thread.sleep(3) else done += n
                if (cancelFlag) break
            }
            produced += block
        }
        if (aborted == null) {   // esperar a que termine de sonar lo que quedó en el anillo
            val tw = System.nanoTime()
            while (NativeUsb.labStreamWritten() - NativeUsb.labStreamPlayedIdx() > rate / 100 && (System.nanoTime() - tw) / 1_000_000 < 4000) Thread.sleep(20)
            Thread.sleep(100)
        }
        val realMs = (System.nanoTime() - t0) / 1_000_000
        out.append("Tiempo real: %d ms (esperado ~%d ms), cuadros enviados al anillo: %d de %d\n".format(realMs, seconds * 1000L, produced, total))
        out.append(text(NativeUsb.labStreamStop()))
        if (aborted != null) out.append("\nInterrumpido: ").append(aborted)
        return out.toString()
    }

    private fun recoverNow(): String {
        val sb = StringBuilder()
        if (claimed) sb.append(text(NativeUsb.labRelease()))
        runCatching { conn?.close() }
        conn = null
        return sb.toString().ifEmpty { "Conexión cerrada." }
    }

    suspend fun recover() {
        busy = true
        add("— 5. Devolver el DAC al sistema —")
        val msg = withContext(Dispatchers.IO) { recoverNow() }
        claimed = false; connected = false; hasVol = false; muted = false
        add(msg)
        add("Si el DAC no vuelve a sonar, desconéctalo y vuelve a conectarlo.")
        busy = false
    }

    suspend fun reset() {
        busy = true
        add("— Reiniciar el dispositivo USB —")
        val r = withContext(Dispatchers.IO) { NativeUsb.labReset() }
        add(text(r))
        busy = false
    }

    /** Al salir de la pantalla, nunca dejamos el DAC sin devolver. */
    fun recoverBlocking() {
        if (claimed || conn != null) {
            recoverNow()
            claimed = false; connected = false; hasVol = false
        }
    }
}

@Composable
fun UsbLabScreen(onBack: () -> Unit) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val clip = LocalClipboardManager.current
    var confirm by remember { mutableStateOf(false) }
    DisposableEffect(Unit) { onDispose { UsbLab.recoverBlocking() } }

    Column(Modifier.fillMaxSize().statusBarsPadding().navigationBarsPadding().padding(16.dp).verticalScroll(rememberScrollState())) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            IconButton(onClick = onBack) { Icon(Icons.Rounded.ArrowBack, "Atrás") }
            Text("Laboratorio USB", style = MaterialTheme.typography.titleLarge)
        }
        Text(
            "EXPERIMENTAL. El paso 2 le quita el DAC al sistema: el audio por USB se corta hasta que lo devuelves. Pausa la música antes. Si al final el DAC no vuelve a sonar, desconéctalo y vuelve a conectarlo.",
            style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.error,
            modifier = Modifier.padding(vertical = 8.dp)
        )
        Button(onClick = { scope.launch { UsbLab.connect(ctx) } }, enabled = !UsbLab.busy, modifier = Modifier.fillMaxWidth()) {
            Text("1. Conectar y leer el DAC")
        }
        Button(onClick = { confirm = true }, enabled = UsbLab.connected && !UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("2. Reclamar el DAC (corta su audio)")
        }
        Button(onClick = { scope.launch { UsbLab.readVolume(ctx) } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("3. Leer el volumen del DAC")
        }
        if (UsbLab.hasVol) {
            val cap = if (UsbLab.allowMax) UsbLab.volMaxDb else UsbLab.volStartDb
            Text("Volumen del DAC: %.1f dB".format(UsbLab.volDb), modifier = Modifier.padding(top = 8.dp))
            if (cap - UsbLab.volMinDb > 0.5f) {
                Slider(
                    value = UsbLab.volDb.coerceIn(UsbLab.volMinDb, cap), valueRange = UsbLab.volMinDb..cap,
                    onValueChange = { UsbLab.volDb = it },
                    onValueChangeFinished = { scope.launch { UsbLab.applyVolume() } },
                    enabled = !UsbLab.busy
                )
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                Switch(checked = UsbLab.allowMax, onCheckedChange = { UsbLab.allowMax = it })
                Text("  Permitir subir hasta el máximo del DAC (cuidado con el oído)", style = MaterialTheme.typography.bodySmall)
            }
            Text(
                "Por seguridad solo puedes bajar el volumen, o volver al nivel con que lo encontramos (%.1f dB).".format(UsbLab.volStartDb),
                style = MaterialTheme.typography.bodySmall
            )
        }
        if (UsbLab.muted) {
            Button(onClick = { scope.launch { UsbLab.unmute() } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
                Text("Quitar el silencio (mute) del DAC")
            }
        }
        Text("Nivel del tono: %d dBFS (más bajo = más suave)".format(UsbLab.toneDb.roundToInt()), modifier = Modifier.padding(top = 10.dp))
        Slider(value = UsbLab.toneDb, valueRange = -60f..-20f, onValueChange = { UsbLab.toneDb = it }, enabled = !UsbLab.busy)
        Text("Sube de a poco: con auriculares sensibles, -30 ya es un nivel cómodo. Empieza bajo.", style = MaterialTheme.typography.bodySmall)
        Button(onClick = { scope.launch { UsbLab.tone(8, 8) } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 10.dp)) {
            Text("4a. Tono: URB de 8 ms x 8")
        }
        Button(onClick = { scope.launch { UsbLab.tone(2, 16) } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("4b. Tono: URB de 2 ms x 16")
        }
        Button(onClick = { scope.launch { UsbLab.tone(16, 8) } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("4c. Tono: URB de 16 ms x 8")
        }
        Button(onClick = { scope.launch { UsbLab.sweep() } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("4d. Barrido automático (≈ 50 s)")
        }
        Button(onClick = { scope.launch { UsbLab.recover() } }, enabled = (UsbLab.claimed || UsbLab.connected) && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("5. Devolver el DAC al sistema")
        }
        Text("Flujo continuo (anillo de datos + hilo propio). Frecuencia en kHz:", modifier = Modifier.padding(top = 12.dp))
        Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
            listOf(44100, 48000, 96000, 192000, 384000).forEach { r ->
                OutlinedButton(onClick = { UsbLab.streamRate = r }, enabled = !UsbLab.busy, contentPadding = PaddingValues(horizontal = 8.dp)) {
                    Text((if (UsbLab.streamRate == r) "✓ " else "") + (if (r % 1000 == 0) "${r / 1000}" else "%.1f".format(r / 1000f)))
                }
            }
        }
        Button(onClick = { scope.launch { UsbLab.streamTest(30) } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("4e. Flujo continuo de 30 s")
        }
        Button(onClick = { scope.launch { UsbLab.streamTest(300) } }, enabled = UsbLab.claimed && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("4f. Flujo continuo de 5 min")
        }
        OutlinedButton(onClick = { UsbLab.cancelStream() }, enabled = UsbLab.streaming, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("Detener el flujo")
        }
        OutlinedButton(onClick = { scope.launch { UsbLab.reset() } }, enabled = UsbLab.connected && !UsbLab.busy, modifier = Modifier.fillMaxWidth().padding(top = 6.dp)) {
            Text("Reiniciar el dispositivo USB (último recurso)")
        }
        Row(horizontalArrangement = Arrangement.spacedBy(8.dp), modifier = Modifier.padding(top = 10.dp)) {
            OutlinedButton(onClick = { clip.setText(AnnotatedString(UsbLab.log)) }) { Text("Copiar") }
            OutlinedButton(onClick = { UsbLab.clearLog() }) { Text("Borrar") }
        }
        Text(
            UsbLab.log.ifEmpty { "(sin mensajes)" },
            fontFamily = FontFamily.Monospace, style = MaterialTheme.typography.bodySmall,
            modifier = Modifier.padding(top = 8.dp)
        )
    }

    if (confirm) {
        AlertDialog(
            onDismissRequest = { confirm = false },
            title = { Text("¿Reclamar el DAC?") },
            text = { Text("El audio de este DAC se cortará hasta que lo devuelvas con el paso 5. Se pausará la música. ¿Continuar?") },
            confirmButton = { TextButton(onClick = { confirm = false; scope.launch { UsbLab.claim() } }) { Text("Continuar") } },
            dismissButton = { TextButton(onClick = { confirm = false }) { Text("Cancelar") } }
        )
    }
}
