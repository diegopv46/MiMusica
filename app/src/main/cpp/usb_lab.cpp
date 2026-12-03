// Etapa 3 del controlador USB propio. SOLO para pruebas desde el "Laboratorio USB":
// reclamar el DAC, leer/fijar su volumen, mandar un tono por transferencias isócronas y devolverlo al sistema.
#include <jni.h>
#include <linux/types.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <sys/resource.h>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifndef USBDEVFS_GET_SPEED
#define USBDEVFS_GET_SPEED _IO('U', 31)
#endif

namespace lab {

void addf(std::string& out, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out += buf;
}

int u16(const uint8_t* p) { return p[0] | (p[1] << 8); }
int s16(const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }

struct Alt {
    int alt = 0, channels = 0, bits = 0, subslot = 0;
    int epAddr = 0, maxPacket = 0, interval = 1, attr = 0;
    bool hasOut = false;
};

struct Session {
    int fd = -1, acIface = -1, acProto = -1, asIface = -1, clockId = -1, fuId = -1;
    std::vector<Alt> alts;
    std::set<int> audioIfaces, claimed;
};

Session S;

// ---------- lectura de descriptores (solo UAC2) ----------
std::string labParse(const std::vector<uint8_t>& d, Session& s) {
    struct Unit { int subtype, id, source, termType; };
    struct AsAlt { int iface; Alt a; };
    std::map<int, Unit> units;
    std::vector<Unit> outs;
    std::vector<AsAlt> found;
    int cfg = 0, curCls = 0, curSub = 0, curAs = -1;
    size_t i = 0;
    const size_t n = d.size();
    while (i + 2 <= n) {
        const int len = d[i];
        if (len < 2 || i + len > n) break;
        const int type = d[i + 1];
        const uint8_t* p = &d[i];
        if (type == 0x02) {
            if (++cfg > 1) break;  // solo la primera configuración
        } else if (type == 0x04 && len >= 9) {
            const int ifn = p[2], alt = p[3], cls = p[5], sub = p[6], proto = p[7];
            curCls = cls; curSub = sub; curAs = -1;
            if (cls == 1) s.audioIfaces.insert(ifn);
            if (cls == 1 && sub == 1 && s.acIface < 0) { s.acIface = ifn; s.acProto = proto; }
            if (cls == 1 && sub == 2 && alt > 0) {
                AsAlt x; x.iface = ifn; x.a.alt = alt;
                found.push_back(x);
                curAs = static_cast<int>(found.size()) - 1;
            }
        } else if (type == 0x24 && len >= 4) {
            const int st = p[2], id = p[3];
            if (curCls == 1 && curSub == 1) {
                const int term = len > 5 ? u16(p + 4) : 0;
                if (st == 0x0A && s.clockId < 0) s.clockId = id;
                else if (st == 0x02) units[id] = Unit{st, id, -1, term};
                else if (st == 0x03) { Unit u{st, id, len > 7 ? p[7] : -1, term}; units[id] = u; outs.push_back(u); }
                else if (st == 0x06) units[id] = Unit{st, id, len > 4 ? p[4] : -1, 0};
            } else if (curAs >= 0) {
                Alt& a = found[curAs].a;
                if (st == 0x01 && len >= 16) a.channels = p[10];
                else if (st == 0x02 && len >= 6 && p[3] == 1) { a.subslot = p[4]; a.bits = p[5]; }
            }
        } else if (type == 0x05 && len >= 7 && curAs >= 0) {
            Alt& a = found[curAs].a;
            const int addr = p[2], attr = p[3];
            if ((attr & 3) == 1 && (addr & 0x80) == 0) {
                a.hasOut = true; a.epAddr = addr; a.attr = attr;
                a.maxPacket = u16(p + 4) & 0x7FF; a.interval = p[6];
            }
        }
        i += len;
    }
    for (const Unit& o : outs) {
        if ((o.termType >> 8) == 0x01) continue;
        int src = o.source, hops = 0;
        while (src > 0 && hops < 6) {
            auto it = units.find(src);
            if (it == units.end()) break;
            if (it->second.subtype == 0x06) { s.fuId = it->second.id; break; }
            src = it->second.source; hops++;
        }
        if (s.fuId >= 0) break;
    }
    for (const AsAlt& x : found) {
        if (!x.a.hasOut) continue;
        if (s.asIface < 0) s.asIface = x.iface;
        if (x.iface == s.asIface) s.alts.push_back(x.a);
    }
    std::string out;
    if (s.acIface < 0) return "ERR;no encontré la interfaz de control de audio";
    if (s.acProto != 0x20) return "ERR;por ahora solo se admite UAC2";
    if (s.asIface < 0 || s.alts.empty()) return "ERR;no encontré una interfaz de streaming con salida";
    addf(out, "OK;control=%d streaming=%d reloj=%d volumen=%d alternativas=", s.acIface, s.asIface, s.clockId, s.fuId);
    for (const Alt& a : s.alts) addf(out, "[alt%d %dbits ep0x%02x max%d] ", a.alt, a.bits, a.epAddr, a.maxPacket);
    addf(out, "interfaces de audio=");
    for (int x : s.audioIfaces) addf(out, "%d ", x);
    return out;
}

int ctrl(int fd, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len, unsigned timeoutMs = 500) {
    usbdevfs_ctrltransfer ct;
    memset(&ct, 0, sizeof(ct));
    ct.bRequestType = type; ct.bRequest = req; ct.wValue = value; ct.wIndex = index;
    ct.wLength = len; ct.timeout = timeoutMs; ct.data = data;
    return ioctl(fd, USBDEVFS_CONTROL, &ct);
}

// ---------- reclamar / devolver ----------
std::string claim() {
    std::string out, errs;
    for (int ifn : S.audioIfaces) {
        usbdevfs_disconnect_claim dc;
        memset(&dc, 0, sizeof(dc));
        dc.interface = static_cast<unsigned int>(ifn);
        dc.flags = 0;  // quitarla pase lo que pase y reclamarla
        if (ioctl(S.fd, USBDEVFS_DISCONNECT_CLAIM, &dc) == 0) S.claimed.insert(ifn);
        else addf(errs, "interfaz %d: error %d (%s); ", ifn, errno, strerror(errno));
    }
    if (!errs.empty()) return "ERR;" + errs;
    addf(out, "OK;reclamadas %zu interfaces", S.claimed.size());
    return out;
}

std::mutex lifeMx;   // serializa claim/release y arranque/parada del flujo (se llaman desde hilos distintos)

std::string release() {
    std::lock_guard<std::mutex> life(lifeMx);
    std::string out;
    for (auto it = S.claimed.rbegin(); it != S.claimed.rend(); ++it) {
        unsigned int ifn = static_cast<unsigned int>(*it);
        if (ioctl(S.fd, USBDEVFS_RELEASEINTERFACE, &ifn) != 0) addf(out, "liberar %u: error %d (%s); ", ifn, errno, strerror(errno));
    }
    int attached = 0, already = 0, none = 0, bad = 0;
    for (int ifn : S.claimed) {
        usbdevfs_ioctl cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.ifno = ifn;
        cmd.ioctl_code = USBDEVFS_CONNECT;
        cmd.data = nullptr;
        errno = 0;
        const int r = ioctl(S.fd, USBDEVFS_IOCTL, &cmd);
        if (r > 0) { attached++; addf(out, "interfaz %d reconectada; ", ifn); }
        else if (r == 0) { none++; addf(out, "interfaz %d: ningún controlador quiso tomarla; ", ifn); }
        else if (errno == EBUSY) { already++; addf(out, "interfaz %d ya estaba asociada; ", ifn); }
        else { bad++; addf(out, "interfaz %d: error %d (%s); ", ifn, errno, strerror(errno)); }
    }
    S.claimed.clear();
    char head[160];
    snprintf(head, sizeof(head), "%s;reconectadas: %d, ya asociadas por el sistema: %d, sin controlador: %d, con error: %d; ",
             (bad || none) ? "ERR" : "OK", attached, already, none, bad);
    return std::string(head) + out;
}

// ---------- volumen (UAC2, unidad de funciones) ----------
std::string readVolume() {
    if (S.fuId < 0) return "ERR;este DAC no tiene unidad de volumen";
    const uint16_t idx = static_cast<uint16_t>((S.fuId << 8) | S.acIface);
    std::string errs;
    for (int ch = 0; ch <= 1; ++ch) {
        uint8_t cur[2] = {0, 0}, rng[8] = {0};
        const uint16_t val = static_cast<uint16_t>((0x02 << 8) | ch);
        const int n1 = ctrl(S.fd, 0xA1, 0x01, val, idx, cur, 2);
        const int e1 = errno;
        const int n2 = ctrl(S.fd, 0xA1, 0x02, val, idx, rng, 8);
        const int e2 = errno;
        if (n1 == 2 && n2 >= 8) {
            char b[128];
            snprintf(b, sizeof(b), "OK;%d;%d;%d;%d;%d", s16(cur), s16(rng + 2), s16(rng + 4), s16(rng + 6), ch);
            return b;
        }
        addf(errs, "canal %d: actual=%d(%s) rango=%d(%s); ", ch, n1, n1 < 0 ? strerror(e1) : "ok", n2, n2 < 0 ? strerror(e2) : "ok");
    }
    return "ERR;" + errs;
}

std::string setVolume(int raw) {
    if (S.fuId < 0) return "ERR;sin unidad de volumen";
    const uint16_t idx = static_cast<uint16_t>((S.fuId << 8) | S.acIface);
    if (raw > 32767) raw = 32767;
    if (raw < -32767) raw = -32767;
    uint8_t b[2] = {static_cast<uint8_t>(raw & 0xFF), static_cast<uint8_t>((raw >> 8) & 0xFF)};
    int ok = 0;
    for (int ch = 0; ch <= 2; ++ch) {
        if (ctrl(S.fd, 0x21, 0x01, static_cast<uint16_t>((0x02 << 8) | ch), idx, b, 2) == 2) ok++;
    }
    char r[96];
    if (ok > 0) { snprintf(r, sizeof(r), "OK;canales fijados: %d", ok); return r; }
    return std::string("ERR;ningún canal aceptó el cambio (") + strerror(errno) + ")";
}

// ---------- tono por transferencias isócronas ----------
// mode -1: leer; 0: quitar silencio; 1: silenciar. Devuelve OK;canal0;canal1;canal2 (1 = silenciado, x = sin control)
std::string mute(int mode) {
    if (S.fuId < 0) return "ERR;sin unidad de funciones";
    const uint16_t idx = static_cast<uint16_t>((S.fuId << 8) | S.acIface);
    std::string out = "OK";
    for (int ch = 0; ch <= 2; ++ch) {
        const uint16_t val = static_cast<uint16_t>((0x01 << 8) | ch);
        if (mode >= 0) {
            uint8_t w = mode ? 1 : 0;
            ctrl(S.fd, 0x21, 0x01, val, idx, &w, 1);
        }
        uint8_t r = 0;
        if (ctrl(S.fd, 0xA1, 0x01, val, idx, &r, 1) == 1) addf(out, ";%d", r ? 1 : 0);
        else out += ";x";
    }
    return out;
}

struct IsoPlan { int pps, channels, bits, subslot, maxPacket; };

struct ToneState {
    double phase = 0;
    int64_t produced = 0, total = 0, acc = 0;
    double amp = 0.015;
    double freq = 440.0;
};

// Rellena un URB isócrono. Devuelve false si algún paquete excede el máximo del endpoint.
bool fillUrb(usbdevfs_urb* urb, uint8_t* buf, int packets, const IsoPlan& plan, ToneState& st, int rate, int endpoint) {
    const int frameBytes = plan.channels * plan.subslot;
    size_t off = 0;
    const double fadeFrames = 0.3 * rate;
    for (int p = 0; p < packets; ++p) {
        st.acc += rate;
        const int frames = static_cast<int>(st.acc / plan.pps);
        st.acc -= static_cast<int64_t>(frames) * plan.pps;
        const size_t bytes = static_cast<size_t>(frames) * frameBytes;
        if (static_cast<int>(bytes) > plan.maxPacket) return false;
        for (int f = 0; f < frames; ++f) {
            double env = 1.0;
            if (st.produced < fadeFrames) env = st.produced / fadeFrames;
            const double left = static_cast<double>(st.total - st.produced);
            if (left < fadeFrames) env = std::fmin(env, left > 0 ? left / fadeFrames : 0.0);
            if (st.produced >= st.total) env = 0.0;
            const double s = st.amp * env * std::sin(st.phase);
            st.phase += 2.0 * M_PI * st.freq / rate;
            if (st.phase > 2.0 * M_PI) st.phase -= 2.0 * M_PI;
            st.produced++;
            for (int c = 0; c < plan.channels; ++c) {
                uint8_t* q = buf + off + static_cast<size_t>(f) * frameBytes + static_cast<size_t>(c) * plan.subslot;
                if (plan.subslot == 3) {
                    const int32_t v = static_cast<int32_t>(s * 8388607.0);
                    q[0] = v & 0xFF; q[1] = (v >> 8) & 0xFF; q[2] = (v >> 16) & 0xFF;
                } else if (plan.subslot == 4) {
                    const int32_t v = static_cast<int32_t>(s * 2147483647.0);
                    q[0] = v & 0xFF; q[1] = (v >> 8) & 0xFF; q[2] = (v >> 16) & 0xFF; q[3] = (v >> 24) & 0xFF;
                } else {
                    const int16_t v = static_cast<int16_t>(s * 32767.0);
                    q[0] = v & 0xFF; q[1] = (v >> 8) & 0xFF;
                }
            }
        }
        urb->iso_frame_desc[p].length = static_cast<unsigned int>(bytes);
        urb->iso_frame_desc[p].actual_length = 0;
        urb->iso_frame_desc[p].status = 0;
        off += bytes;
    }
    urb->type = USBDEVFS_URB_TYPE_ISO;
    urb->endpoint = static_cast<unsigned char>(endpoint);
    urb->flags = USBDEVFS_URB_ISO_ASAP;
    urb->buffer = buf;
    urb->buffer_length = static_cast<int>(off);
    urb->number_of_packets = packets;
    urb->status = 0;
    urb->actual_length = 0;
    urb->error_count = 0;
    return true;
}

int64_t nowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

struct StreamResult {
    bool ok = false;
    std::string fail, info;
    int submitted = 0, completed = 0, badStatus = 0, lastStatus = 0, rearms = 0;
    int64_t elapsed = 0, maxGap = 0;
    long long tds = 0;
    std::vector<int> firstFrames, lastFrames;
};

// Envía un tono por transferencias isócronas. rearmEvery > 0: cada tantas transferencias vacía la cola
// y vuelve a activar la alternativa (prueba de una posible solución al atasco en alta velocidad).
StreamResult runTone(int rate, int ms, int ampDb, int urbMs, int nUrbReq, int rearmEvery, bool avoid) {
    StreamResult R;
    if (S.claimed.empty()) { R.fail = "primero hay que reclamar el DAC"; return R; }
    const Alt* chosen = nullptr;
    for (const Alt& a : S.alts) if (a.bits == 24 && a.channels == 2) { chosen = &a; break; }
    if (!chosen) for (const Alt& a : S.alts) if (a.channels == 2) { chosen = &a; break; }
    if (!chosen) { R.fail = "no hay una alternativa estéreo"; return R; }
    if (chosen->interval != 1) { R.fail = "intervalo de endpoint no soportado"; return R; }

    if (S.clockId >= 0) {
        const uint16_t cidx = static_cast<uint16_t>((S.clockId << 8) | S.acIface);
        uint8_t b[4] = {static_cast<uint8_t>(rate & 0xFF), static_cast<uint8_t>((rate >> 8) & 0xFF),
                        static_cast<uint8_t>((rate >> 16) & 0xFF), static_cast<uint8_t>((rate >> 24) & 0xFF)};
        if (ctrl(S.fd, 0x21, 0x01, 0x0100, cidx, b, 4) != 4) {
            R.fail = std::string("no pude fijar la frecuencia en el reloj (") + strerror(errno) + ")";
            return R;
        }
    }
    usbdevfs_setinterface si;
    si.interface = static_cast<unsigned int>(S.asIface);
    si.altsetting = static_cast<unsigned int>(chosen->alt);
    if (ioctl(S.fd, USBDEVFS_SETINTERFACE, &si) != 0) {
        R.fail = std::string("no pude activar la alternativa (") + strerror(errno) + ")";
        return R;
    }
    const int speed = ioctl(S.fd, USBDEVFS_GET_SPEED);
    const bool hs = speed >= 3;
    IsoPlan plan{(hs ? 8000 : 1000), chosen->channels, chosen->bits, chosen->subslot, chosen->maxPacket};
    const int packetsPerUrb = std::max(1, std::min(128, hs ? urbMs * 8 : urbMs));
    const int nUrb = std::max(2, std::min(32, nUrbReq));
    addf(R.info, "%s, alt %d (%d bits), URB de %d paquetes (%d ms) x %d", hs ? "alta velocidad" : "velocidad completa",
         chosen->alt, chosen->bits, packetsPerUrb, hs ? packetsPerUrb / 8 : packetsPerUrb, nUrb);
    if (rearmEvery > 0) addf(R.info, ", reactivando cada %d", rearmEvery);
    if (avoid) addf(R.info, ", evitando terminar un URB en el límite de segmento");

    const size_t urbSize = sizeof(usbdevfs_urb) + static_cast<size_t>(packetsPerUrb) * sizeof(usbdevfs_iso_packet_desc);
    std::vector<usbdevfs_urb*> urbs(nUrb, nullptr);
    std::vector<std::vector<uint8_t>> bufs(nUrb);
    for (int i = 0; i < nUrb; ++i) {
        urbs[i] = static_cast<usbdevfs_urb*>(calloc(1, urbSize));
        bufs[i].assign(static_cast<size_t>(packetsPerUrb) * plan.maxPacket, 0);
        urbs[i]->usercontext = reinterpret_cast<void*>(static_cast<intptr_t>(i));
    }
    ToneState st;
    st.total = static_cast<int64_t>(rate) * ms / 1000;
    st.amp = std::pow(10.0, ampDb / 20.0);

    int inflight = 0;
    long long cumTd = 0;
    auto submit = [&](usbdevfs_urb* u, int i) -> bool {
        int n = packetsPerUrb;
        if (avoid) {
            while (n > 1 && (((cumTd + n) % 255) == 0 || ((cumTd + n) % 255) == 254)) n--;
        }
        if (!fillUrb(u, bufs[i].data(), n, plan, st, rate, chosen->epAddr)) { R.fail = "un paquete excede el máximo del endpoint"; return false; }
        if (ioctl(S.fd, USBDEVFS_SUBMITURB, u) != 0) { addf(R.fail, "SUBMITURB falló: %d (%s)", errno, strerror(errno)); return false; }
        inflight++; R.submitted++;
        cumTd += n; R.tds = cumTd;
        return true;
    };
    auto prime = [&]() -> bool {
        for (int i = 0; i < nUrb && st.produced < st.total; ++i) if (!submit(urbs[i], i)) return false;
        return true;
    };

    int sinceRearm = 0;
    bool draining = false;
    const int64_t t0 = nowMs();
    int64_t lastDone = t0;
    prime();
    while (R.fail.empty() && inflight > 0) {
        pollfd pfd{S.fd, POLLOUT, 0};
        if (poll(&pfd, 1, 1000) <= 0) {
            addf(R.fail, "se atascó: %d completados en %lld ms, %d en vuelo, hueco máximo previo %lld ms",
                 R.completed, static_cast<long long>(nowMs() - t0), inflight, static_cast<long long>(R.maxGap));
            addf(R.fail, ", paquetes enviados %lld (resto mod 255: %lld)", R.tds, R.tds % 255);
            break;
        }
        usbdevfs_urb* done = nullptr;
        if (ioctl(S.fd, USBDEVFS_REAPURBNDELAY, &done) != 0) {
            if (errno == EAGAIN) continue;
            addf(R.fail, "REAPURB falló: %d (%s)", errno, strerror(errno));
            break;
        }
        inflight--; R.completed++; sinceRearm++;
        const int64_t t = nowMs();
        R.maxGap = std::max<int64_t>(R.maxGap, t - lastDone);
        lastDone = t;
        if (R.firstFrames.size() < 3) R.firstFrames.push_back(done->start_frame);
        R.lastFrames.push_back(done->start_frame);
        if (R.lastFrames.size() > 3) R.lastFrames.erase(R.lastFrames.begin());
        if (done->status != 0 || done->error_count != 0) { R.badStatus++; R.lastStatus = done->status; }
        if (!draining && rearmEvery > 0 && sinceRearm >= rearmEvery) draining = true;
        if (!draining && st.produced < st.total) {
            const int i = static_cast<int>(reinterpret_cast<intptr_t>(done->usercontext));
            if (!submit(done, i)) break;
        }
        if (draining && inflight == 0 && st.produced < st.total) {
            si.altsetting = 0;
            ioctl(S.fd, USBDEVFS_SETINTERFACE, &si);
            si.altsetting = static_cast<unsigned int>(chosen->alt);
            ioctl(S.fd, USBDEVFS_SETINTERFACE, &si);
            R.rearms++; sinceRearm = 0; draining = false; cumTd = 0;
            if (!prime()) break;
        }
    }
    if (inflight > 0) {
        for (int i = 0; i < nUrb; ++i) ioctl(S.fd, USBDEVFS_DISCARDURB, urbs[i]);
        for (int k = 0; k < 50 && inflight > 0; ++k) {
            usbdevfs_urb* done = nullptr;
            if (ioctl(S.fd, USBDEVFS_REAPURBNDELAY, &done) == 0) inflight--; else usleep(2000);
        }
    }
    si.altsetting = 0;
    ioctl(S.fd, USBDEVFS_SETINTERFACE, &si);
    for (auto* u : urbs) free(u);
    R.elapsed = nowMs() - t0;
    R.ok = R.fail.empty();
    return R;
}

std::string tone(int rate, int ms, int ampDb, int urbMs, int nUrb, int rearmEvery, bool avoid) {
    StreamResult R = runTone(rate, ms, ampDb, urbMs, nUrb, rearmEvery, avoid);
    std::string out = R.info;
    if (!R.info.empty()) out += "; ";
    addf(out, "enviados: %d, completados: %d, con error: %d", R.submitted, R.completed, R.badStatus);
    if (R.badStatus) addf(out, " (último estado %d)", R.lastStatus);
    if (rearmEvery > 0) addf(out, ", reactivaciones: %d", R.rearms);
    addf(out, ", hueco máximo: %lld ms, duración: %lld ms", static_cast<long long>(R.maxGap), static_cast<long long>(R.elapsed));
    return (R.ok ? "OK;" : "ERR;") + out + (R.ok ? "" : " · " + R.fail);
}

// Prueba varias configuraciones seguidas y resume cuál aguanta. "evita" = ningún URB termina en el límite de segmento del anillo.
std::string sweep(int rate, int ms, int ampDb) {
    struct Cfg { int urbMs, n, rearm; bool avoid; };
    const std::vector<Cfg> cfgs = {{1, 32, 0, false}, {1, 32, 0, true}, {2, 16, 0, false}, {2, 16, 0, true},
                                   {16, 8, 0, false}, {16, 8, 0, true}, {8, 8, 0, true}, {4, 16, 0, true}};
    std::string out;
    for (const Cfg& c : cfgs) {
        StreamResult R = runTone(rate, ms, ampDb, c.urbMs, c.n, c.rearm, c.avoid);
        addf(out, "URB %2d ms x%2d%s: %s | completados %d de %d enviados, %lld ms, hueco máx %lld ms, errores %d",
             c.urbMs, c.n, c.avoid ? " (evita)" : "", R.ok ? "AGUANTÓ" : "SE ATASCÓ",
             R.completed, R.submitted, static_cast<long long>(R.elapsed), static_cast<long long>(R.maxGap), R.badStatus);
        if (!R.ok) addf(out, " [%s]", R.fail.c_str());
        out += "\n";
        usleep(300000);
    }
    return "OK;" + out;
}

// ---------- motor de flujo continuo: anillo de datos + hilo que alimenta el endpoint isócrono ----------
struct Engine {
    std::atomic<bool> running{false}, stopReq{false}, paused{false}, flushReq{false}, stalled{false};
    std::atomic<uint64_t> wr{0}, rd{0}, flushTo{0}, playedIdx{0};
    std::atomic<int> effPpu{0};
    std::atomic<int64_t> played{0}, underruns{0}, silencePackets{0}, urbsDone{0}, badUrbs{0}, maxGapMs{0}, submitted{0};
    std::thread th;
    std::vector<uint8_t> ring;
    size_t capFrames = 0, mask = 0;
    int rate = 0, channels = 2, bits = 24, subslot = 3, frameBytes = 6, maxPacket = 0, ep = 0, alt = 0, asIface = 0;
    int pps = 8000, packetsPerUrb = 0, nUrb = 8, prefillFrames = 0;
    std::mutex m;
    std::string error, info;
};
Engine E;

void engineInitRing(Engine& e, double seconds) {
    size_t need = static_cast<size_t>(e.rate * seconds);
    size_t cap = 1024;
    while (cap < need) cap <<= 1;
    e.capFrames = cap;
    e.mask = cap - 1;
    e.ring.assign(cap * static_cast<size_t>(e.frameBytes), 0);
    e.wr = 0; e.rd = 0; e.flushTo = 0; e.flushReq = false;
}

// Productor: recibe float intercalado y lo guarda ya convertido al formato del DAC. Devuelve los cuadros aceptados.
int engineWrite(Engine& e, const float* in, int frames) {
    const uint64_t w = e.wr.load(std::memory_order_relaxed);
    const uint64_t r = e.rd.load(std::memory_order_acquire);
    const uint64_t freeF = e.capFrames - (w - r);
    const int n = static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(frames), freeF));
    for (int f = 0; f < n; ++f) {
        uint8_t* dst = &e.ring[static_cast<size_t>((w + static_cast<uint64_t>(f)) & e.mask) * static_cast<size_t>(e.frameBytes)];
        for (int c = 0; c < e.channels; ++c) {
            float x = in[static_cast<size_t>(f) * static_cast<size_t>(e.channels) + static_cast<size_t>(c)];
            if (!(x == x)) x = 0.0f;
            if (x > 1.0f) x = 1.0f; else if (x < -1.0f) x = -1.0f;
            uint8_t* q = dst + static_cast<size_t>(c) * static_cast<size_t>(e.subslot);
            if (e.subslot == 3) {
                const int32_t v = static_cast<int32_t>(lrintf(x * 8388607.0f));
                q[0] = v & 0xFF; q[1] = (v >> 8) & 0xFF; q[2] = (v >> 16) & 0xFF;
            } else if (e.subslot == 4) {
                const int32_t v = static_cast<int32_t>(llrint(static_cast<double>(x) * 2147483647.0));
                q[0] = v & 0xFF; q[1] = (v >> 8) & 0xFF; q[2] = (v >> 16) & 0xFF; q[3] = (v >> 24) & 0xFF;
            } else {
                const int16_t v = static_cast<int16_t>(lrintf(x * 32767.0f));
                q[0] = v & 0xFF; q[1] = (v >> 8) & 0xFF;
            }
        }
    }
    e.wr.store(w + static_cast<uint64_t>(n), std::memory_order_release);
    return n;
}

// Descarta lo escrito hasta ahora (para saltos de posición); lo que se escriba después se conserva.
void engineFlush(Engine& e) {
    e.flushTo.store(e.wr.load(std::memory_order_acquire), std::memory_order_release);
    e.flushReq.store(true, std::memory_order_release);
}

// Consumidor: llena n paquetes desde el anillo (o con silencio si falta). Devuelve los cuadros de datos reales usados.
int packetsFromRing(Engine& e, uint8_t* buf, int n, int64_t& acc, bool& inUnder, unsigned* lens, bool& tooBig) {
    size_t off = 0;
    int data = 0;
    for (int p = 0; p < n; ++p) {
        acc += e.rate;
        const int frames = static_cast<int>(acc / e.pps);
        acc -= static_cast<int64_t>(frames) * e.pps;
        const size_t bytes = static_cast<size_t>(frames) * static_cast<size_t>(e.frameBytes);
        if (bytes > static_cast<size_t>(e.maxPacket)) { tooBig = true; return data; }
        if (e.flushReq.exchange(false, std::memory_order_acq_rel)) {
            const uint64_t ft = e.flushTo.load(std::memory_order_acquire);
            if (ft > e.rd.load(std::memory_order_relaxed)) e.rd.store(ft, std::memory_order_release);
        }
        const uint64_t r = e.rd.load(std::memory_order_relaxed);
        const uint64_t w = e.wr.load(std::memory_order_acquire);
        const bool paused = e.paused.load(std::memory_order_relaxed);
        if (!paused && w - r >= static_cast<uint64_t>(frames)) {
            const size_t start = static_cast<size_t>(r & e.mask);
            const size_t first = std::min<size_t>(static_cast<size_t>(frames), e.capFrames - start);
            memcpy(buf + off, &e.ring[start * static_cast<size_t>(e.frameBytes)], first * static_cast<size_t>(e.frameBytes));
            if (first < static_cast<size_t>(frames)) {
                memcpy(buf + off + first * static_cast<size_t>(e.frameBytes), &e.ring[0], (static_cast<size_t>(frames) - first) * static_cast<size_t>(e.frameBytes));
            }
            e.rd.store(r + static_cast<uint64_t>(frames), std::memory_order_release);
            data += frames;
            inUnder = false;
        } else {
            memset(buf + off, 0, bytes);
            e.silencePackets++;
            if (!paused && !inUnder) { e.underruns++; inUnder = true; }
        }
        lens[p] = static_cast<unsigned>(bytes);
        off += bytes;
    }
    return data;
}

void engineFail(const std::string& msg) {
    std::lock_guard<std::mutex> g(E.m);
    if (E.error.empty()) E.error = msg;
}

void engineRun() {
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), -19);
    const int nUrb = E.nUrb, ppu = E.packetsPerUrb;
    const size_t urbSize = sizeof(usbdevfs_urb) + static_cast<size_t>(ppu) * sizeof(usbdevfs_iso_packet_desc);
    std::vector<usbdevfs_urb*> urbs(static_cast<size_t>(nUrb), nullptr);
    std::vector<std::vector<uint8_t>> bufs(static_cast<size_t>(nUrb));
    std::vector<int> dataFrames(static_cast<size_t>(nUrb), 0);
    for (int i = 0; i < nUrb; ++i) {
        urbs[static_cast<size_t>(i)] = static_cast<usbdevfs_urb*>(calloc(1, urbSize));
        bufs[static_cast<size_t>(i)].assign(static_cast<size_t>(ppu) * static_cast<size_t>(E.maxPacket), 0);
        urbs[static_cast<size_t>(i)]->usercontext = reinterpret_cast<void*>(static_cast<intptr_t>(i));
    }
    int inflight = 0;
    long long cumTd = 0;
    int64_t acc = 0;
    bool inUnder = false;

    std::vector<uint64_t> rdEnd(static_cast<size_t>(nUrb), 0);
    int curPpu = ppu;
    auto submit = [&](int i) -> bool {
        usbdevfs_urb* u = urbs[static_cast<size_t>(i)];
        for (int attempt = 0; attempt < 6; ++attempt) {
            int n = curPpu;
            while (n > 1 && (((cumTd + n) % 255) == 0 || ((cumTd + n) % 255) == 254)) n--;  // evitar terminar en el límite de segmento
            unsigned lens[128];
            bool tooBig = false;
            uint8_t* buf = bufs[static_cast<size_t>(i)].data();
            dataFrames[static_cast<size_t>(i)] = packetsFromRing(E, buf, n, acc, inUnder, lens, tooBig);
            if (tooBig) { engineFail("un paquete excede el máximo del endpoint"); return false; }
            rdEnd[static_cast<size_t>(i)] = E.rd.load(std::memory_order_acquire);
            size_t off = 0;
            for (int p = 0; p < n; ++p) {
                u->iso_frame_desc[p].length = lens[p];
                u->iso_frame_desc[p].actual_length = 0;
                u->iso_frame_desc[p].status = 0;
                off += lens[p];
            }
            u->type = USBDEVFS_URB_TYPE_ISO;
            u->endpoint = static_cast<unsigned char>(E.ep);
            u->flags = USBDEVFS_URB_ISO_ASAP;
            u->buffer = buf;
            u->buffer_length = static_cast<int>(off);
            u->number_of_packets = n;
            u->status = 0; u->actual_length = 0; u->error_count = 0;
            if (ioctl(S.fd, USBDEVFS_SUBMITURB, u) == 0) {
                cumTd += n;
                inflight++;
                E.submitted++;
                E.effPpu = curPpu;
                return true;
            }
            if (errno == ENOMEM && E.submitted.load() == 0 && curPpu > 8) { curPpu /= 2; continue; }  // el primer envío no cabe: URB más chico
            engineFail(std::string("SUBMITURB falló: ") + strerror(errno));
            return false;
        }
        engineFail("no pude enviar ni con URB reducido");
        return false;
    };

    const int64_t tw = nowMs();
    while (!E.stopReq.load() && (E.wr.load(std::memory_order_acquire) - E.rd.load(std::memory_order_relaxed)) < static_cast<uint64_t>(E.prefillFrames)) {
        if (nowMs() - tw > 10000) { engineFail("no llegaron datos suficientes en 10 s"); break; }
        usleep(2000);
    }
    bool good = !E.stopReq.load();
    {
        std::lock_guard<std::mutex> g(E.m);
        if (!E.error.empty()) good = false;
    }
    for (int i = 0; i < nUrb && good; ++i) good = submit(i);
    int stallMs = 0;
    int64_t lastDone = nowMs();
    while (good && inflight > 0 && !E.stopReq.load()) {
        pollfd pfd{S.fd, POLLOUT, 0};
        const int pr = poll(&pfd, 1, 200);
        if (pr == 0) {
            stallMs += 200;
            if (stallMs >= 1000) { engineFail("el endpoint dejó de completar transferencias (atasco)"); E.stalled = true; break; }
            continue;
        }
        if (pr < 0) { if (errno == EINTR) continue; engineFail(std::string("poll falló: ") + strerror(errno)); break; }
        stallMs = 0;
        usbdevfs_urb* done = nullptr;
        if (ioctl(S.fd, USBDEVFS_REAPURBNDELAY, &done) != 0) {
            if (errno == EAGAIN) continue;
            engineFail(std::string("REAPURB falló: ") + strerror(errno));
            break;
        }
        inflight--;
        const int i = static_cast<int>(reinterpret_cast<intptr_t>(done->usercontext));
        E.played += dataFrames[static_cast<size_t>(i)];
        E.playedIdx.store(rdEnd[static_cast<size_t>(i)], std::memory_order_release);
        E.urbsDone++;
        const int64_t t = nowMs();
        if (t - lastDone > E.maxGapMs.load()) E.maxGapMs = t - lastDone;
        lastDone = t;
        if (done->status != 0 || done->error_count != 0) E.badUrbs++;
        if (!submit(i)) break;
    }
    if (inflight > 0) {
        for (int i = 0; i < nUrb; ++i) ioctl(S.fd, USBDEVFS_DISCARDURB, urbs[static_cast<size_t>(i)]);
        for (int k = 0; k < 100 && inflight > 0; ++k) {
            usbdevfs_urb* done = nullptr;
            if (ioctl(S.fd, USBDEVFS_REAPURBNDELAY, &done) == 0) inflight--; else usleep(2000);
        }
    }
    usbdevfs_setinterface si;
    si.interface = static_cast<unsigned int>(E.asIface);
    si.altsetting = 0;
    ioctl(S.fd, USBDEVFS_SETINTERFACE, &si);
    for (auto* u : urbs) free(u);
    E.running = false;
}

std::string streamStats() {
    std::string err;
    {
        std::lock_guard<std::mutex> g(E.m);
        err = E.error;
    }
    const uint64_t w = E.wr.load(), r = E.rd.load();
    std::string out = "OK;";
    addf(out, "activo=%d; en cola=%llu cuadros; baches (underruns)=%lld; paquetes de silencio=%lld; reproducidos=%lld cuadros; URBs completados=%lld; con error=%lld; atasco=%s; hueco máx=%lld ms; URB efectivo=%d paquetes",
         E.running.load() ? 1 : 0, static_cast<unsigned long long>(w - r), static_cast<long long>(E.underruns.load()),
         static_cast<long long>(E.silencePackets.load()), static_cast<long long>(E.played.load()),
         static_cast<long long>(E.urbsDone.load()), static_cast<long long>(E.badUrbs.load()),
         E.stalled.load() ? "SÍ" : "no", static_cast<long long>(E.maxGapMs.load()), E.effPpu.load());
    if (!err.empty()) addf(out, "; error: %s", err.c_str());
    return out;
}

std::string streamStart(int rate, int urbMs, int nUrbReq, int prefillMs, bool startPaused) {
    std::lock_guard<std::mutex> life(lifeMx);
    if (E.running.load()) return "ERR;ya hay un flujo activo";
    if (E.th.joinable()) E.th.join();
    if (S.claimed.empty()) return "ERR;primero hay que reclamar el DAC";
    const Alt* chosen = nullptr;
    for (int want : {24, 32, 16}) {
        for (const Alt& a : S.alts) if (a.channels == 2 && a.bits == want) { chosen = &a; break; }
        if (chosen) break;
    }
    if (!chosen) return "ERR;no hay una alternativa estéreo";
    if (chosen->interval != 1) return "ERR;intervalo de endpoint no soportado";
    if (S.clockId >= 0) {
        const uint16_t cidx = static_cast<uint16_t>((S.clockId << 8) | S.acIface);
        uint8_t b[4] = {static_cast<uint8_t>(rate & 0xFF), static_cast<uint8_t>((rate >> 8) & 0xFF),
                        static_cast<uint8_t>((rate >> 16) & 0xFF), static_cast<uint8_t>((rate >> 24) & 0xFF)};
        if (ctrl(S.fd, 0x21, 0x01, 0x0100, cidx, b, 4) != 4) {
            return std::string("ERR;el DAC no aceptó ") + std::to_string(rate) + " Hz (" + strerror(errno) + ")";
        }
        uint8_t r[4] = {0, 0, 0, 0};
        if (ctrl(S.fd, 0xA1, 0x01, 0x0100, cidx, r, 4) == 4) {
            const int actual = r[0] | (r[1] << 8) | (r[2] << 16) | (r[3] << 24);
            if (actual != rate) return "ERR;el DAC respondió " + std::to_string(actual) + " Hz en lugar de " + std::to_string(rate);
        }
    }
    const int speed = ioctl(S.fd, USBDEVFS_GET_SPEED);
    const bool hs = speed >= 3;
    E.rate = rate; E.channels = chosen->channels; E.bits = chosen->bits; E.subslot = chosen->subslot;
    E.frameBytes = chosen->channels * chosen->subslot;
    E.maxPacket = chosen->maxPacket; E.ep = chosen->epAddr; E.alt = chosen->alt; E.asIface = S.asIface;
    E.pps = hs ? 8000 : 1000;
    const int maxFrames = (rate + E.pps - 1) / E.pps;
    if (maxFrames * E.frameBytes > E.maxPacket) {
        return "ERR;" + std::to_string(rate) + " Hz no cabe en el paquete máximo del endpoint (" + std::to_string(E.maxPacket) + " bytes)";
    }
    usbdevfs_setinterface si;
    si.interface = static_cast<unsigned int>(S.asIface);
    si.altsetting = static_cast<unsigned int>(chosen->alt);
    if (ioctl(S.fd, USBDEVFS_SETINTERFACE, &si) != 0) return std::string("ERR;no pude activar la alternativa (") + strerror(errno) + ")";
    E.packetsPerUrb = std::max(1, std::min(128, hs ? urbMs * 8 : urbMs));
    E.packetsPerUrb = std::min(E.packetsPerUrb, std::max(1, 16384 / (maxFrames * E.frameBytes)));  // el kernel puede negar buffers contiguos grandes
    E.nUrb = std::max(2, std::min(32, nUrbReq));
    E.prefillFrames = static_cast<int>(static_cast<int64_t>(rate) * std::max(0, prefillMs) / 1000);
    engineInitRing(E, 0.8);
    E.paused = startPaused; E.stopReq = false; E.stalled = false;
    E.playedIdx = 0; E.effPpu = 0;
    E.played = 0; E.underruns = 0; E.silencePackets = 0; E.urbsDone = 0; E.badUrbs = 0; E.maxGapMs = 0; E.submitted = 0;
    {
        std::lock_guard<std::mutex> g(E.m);
        E.error.clear();
    }
    E.running = true;
    E.th = std::thread(engineRun);
    char info[200];
    snprintf(info, sizeof(info), "%s, %d Hz, %d bits, URB de %d paquetes x %d, anillo de %zu cuadros, relleno previo %d ms",
             hs ? "alta velocidad" : "velocidad completa", rate, chosen->bits, E.packetsPerUrb, E.nUrb, E.capFrames, prefillMs);
    return std::string("OK;") + info;
}

std::string streamStop() {
    std::lock_guard<std::mutex> life(lifeMx);
    E.stopReq = true;
    if (E.th.joinable()) E.th.join();
    E.running = false;
    return streamStats();
}

// Pide al sistema que vuelva a asociar un controlador a cada interfaz del dispositivo (p. ej. tras un cierre brusco con el DAC reclamado).
std::string recoverDevice(int fd) {
    if (fd < 0) return "ERR;sin descriptor";
    int attached = 0, already = 0, none = 0, bad = 0;
    std::string detail;
    for (int ifn = 0; ifn < 32; ++ifn) {
        usbdevfs_ioctl cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.ifno = ifn;
        cmd.ioctl_code = USBDEVFS_CONNECT;
        cmd.data = nullptr;
        errno = 0;
        const int r = ioctl(fd, USBDEVFS_IOCTL, &cmd);
        if (r > 0) { attached++; addf(detail, "interfaz %d reconectada; ", ifn); }
        else if (r == 0) { none++; addf(detail, "interfaz %d: ningún controlador quiso tomarla; ", ifn); }
        else if (errno == EBUSY) { already++; }
        else if (errno == ENOENT) { /* no existe esa interfaz */ }
        else { bad++; addf(detail, "interfaz %d: error %d (%s); ", ifn, errno, strerror(errno)); }
    }
    char head[160];
    snprintf(head, sizeof(head), "%s;reconectadas: %d, ya asociadas: %d, sin controlador: %d, con error: %d; ",
             bad ? "ERR" : "OK", attached, already, none, bad);
    return std::string(head) + detail;
}

std::string jstr(JNIEnv* env, jstring s) { (void)env; (void)s; return ""; }

}  // namespace lab

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labOpen(JNIEnv* env, jobject, jint fd, jbyteArray desc) {
    lab::S = lab::Session();
    lab::S.fd = fd;
    std::vector<uint8_t> d;
    if (desc != nullptr) {
        const jsize n = env->GetArrayLength(desc);
        d.resize(static_cast<size_t>(n));
        env->GetByteArrayRegion(desc, 0, n, reinterpret_cast<jbyte*>(d.data()));
    }
    return env->NewStringUTF(lab::labParse(d, lab::S).c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labClaim(JNIEnv* env, jobject) { return env->NewStringUTF(lab::claim().c_str()); }

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labVolume(JNIEnv* env, jobject) { return env->NewStringUTF(lab::readVolume().c_str()); }

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labSetVolume(JNIEnv* env, jobject, jint raw) { return env->NewStringUTF(lab::setVolume(raw).c_str()); }

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labTone(JNIEnv* env, jobject, jint rate, jint ms, jint ampDb, jint urbMs, jint nUrb, jint rearm, jint avoid) {
    return env->NewStringUTF(lab::tone(rate, ms, ampDb, urbMs, nUrb, rearm, avoid != 0).c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labSweep(JNIEnv* env, jobject, jint rate, jint ms, jint ampDb) {
    return env->NewStringUTF(lab::sweep(rate, ms, ampDb).c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labMute(JNIEnv* env, jobject, jint mode) {
    return env->NewStringUTF(lab::mute(mode).c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labRelease(JNIEnv* env, jobject) { return env->NewStringUTF(lab::release().c_str()); }

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labReset(JNIEnv* env, jobject) {
    const int r = ioctl(lab::S.fd, USBDEVFS_RESET, 0);
    std::string out = r == 0 ? "OK;dispositivo reiniciado" : std::string("ERR;no pude reiniciarlo (") + strerror(errno) + ")";
    return env->NewStringUTF(out.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labStreamStart(JNIEnv* env, jobject, jint rate, jint urbMs, jint nUrb, jint prefillMs, jint startPaused) {
    return env->NewStringUTF(lab::streamStart(rate, urbMs, nUrb, prefillMs, startPaused != 0).c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_example_mimusica_NativeUsb_labStreamWrite(JNIEnv* env, jobject, jobject buf, jint offsetFrames, jint frames) {
    if (!lab::E.running.load()) return -1;
    float* p = static_cast<float*>(env->GetDirectBufferAddress(buf));
    if (!p) return -2;
    return lab::engineWrite(lab::E, p + static_cast<size_t>(offsetFrames) * 2, frames);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labStreamStats(JNIEnv* env, jobject) {
    return env->NewStringUTF(lab::streamStats().c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labStreamStop(JNIEnv* env, jobject) {
    return env->NewStringUTF(lab::streamStop().c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_mimusica_NativeUsb_labStreamPause(JNIEnv*, jobject, jint paused) {
    lab::E.paused = paused != 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_mimusica_NativeUsb_labStreamFlush(JNIEnv*, jobject) {
    lab::engineFlush(lab::E);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_example_mimusica_NativeUsb_labStreamPlayedIdx(JNIEnv*, jobject) {
    return static_cast<jlong>(lab::E.playedIdx.load(std::memory_order_acquire));
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_example_mimusica_NativeUsb_labStreamWritten(JNIEnv*, jobject) {
    return static_cast<jlong>(lab::E.wr.load(std::memory_order_acquire));
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_mimusica_NativeUsb_labRecover(JNIEnv* env, jobject, jint fd) {
    return env->NewStringUTF(lab::recoverDevice(fd).c_str());
}
