package com.example.mimusica

/** Puente con el módulo nativo del controlador USB propio (libusbaudio.so). */
object NativeUsb {
    val available: Boolean = runCatching { System.loadLibrary("usbaudio") }.isSuccess

    external fun version(): String
    external fun probe(fd: Int, descriptors: ByteArray): String

    // Laboratorio USB (etapa 3)
    external fun labOpen(fd: Int, descriptors: ByteArray): String
    external fun labClaim(): String
    external fun labVolume(): String
    external fun labSetVolume(raw: Int): String
    external fun labTone(rate: Int, ms: Int, ampDb: Int, urbMs: Int, nUrb: Int, rearm: Int, avoid: Int): String
    external fun labSweep(rate: Int, ms: Int, ampDb: Int): String
    external fun labMute(mode: Int): String
    external fun labStreamStart(rate: Int, urbMs: Int, nUrb: Int, prefillMs: Int, startPaused: Int): String
    external fun labStreamPlayedIdx(): Long
    external fun labStreamWritten(): Long
    external fun labStreamWrite(buf: java.nio.ByteBuffer, offsetFrames: Int, frames: Int): Int
    external fun labStreamStats(): String
    external fun labStreamStop(): String
    external fun labStreamPause(paused: Int)
    external fun labStreamFlush()
    external fun labRecover(fd: Int): String
    external fun labRelease(): String
    external fun labReset(): String

    fun versionOrError(): String =
        if (!available) "no se pudo cargar (¿falló la compilación nativa?)"
        else runCatching { version() }.getOrElse { "error: ${it.message}" }
}
