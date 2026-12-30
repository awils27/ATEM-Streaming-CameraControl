"""Stand-in for an ATEM Streaming Bridge: accepts a Web Presenter's SRT stream
and sends it our own tally and camera control. No bridge or ATEM needed. Video
is discarded.

  python bridge_standin.py              control by typing
  python bridge_standin.py --pattern    loop a tally pattern on one input
  python bridge_standin.py --demo       tally, iris and gain on all cameras, twice

  python bridge_standin.py --talkback [FILE.wav]
                                        also send talkback audio

Set the Web Presenter to "Custom URL H.264", srt://<this PC>:1935. Then type a
camera number (1-20) or "all", and a command:
  1 program | 1 preview | 1 both | 1 off     tally
  1 iris 5.6                                 f-number, 1.0 to 64
  1 gain 6                                   dB, -12 to 36
  1 record | 1 stop                          recording on the camera
  tone | play                                2 s test tone, or FILE.wav (--talkback)
"all" ignores camera IDs. "off" clears all tally. "quit" stops.
"""
import argparse, array, collections, math, os, queue, select, socket, struct, sys, threading, time, wave

STATES = {'off': 0, 'program': 1, 'preview': 2, 'both': 3}
PATTERN = [('off', 4), ('program', 4), ('preview', 4)] + [('off', .5), ('program', .5)] * 3
FLASH = [('all off', .5), ('all program', .5)] * 3
DEMO = [('off', 20)] + ([('all program', 5), ('all preview', 5), ('all off', 3),
                         ('all iris 1.2', 5), ('all iris 22', 6), ('all iris 1.2', 6),
                         ('all gain 12', 6), ('all gain 0', 6)] + FLASH + [('all off', 3)]) * 2
BMOS = bytes.fromhex('424d4f53 01000100 0d000000 e2000000')   # sent by a real bridge
PSI = [bytes.fromhex(h).ljust(188, b'\xff') for h in (
    '47400010 0000b00d0001c300000001f000b41fd490',
    '47500010 0002b0120001c10000e100f00080e100f0000105ea77',
    '47401110 0042f0160001c100000001ff0001fc80054803010000 26a145b0')]
SEQ = 0x7fffffff


def tally_bytes(inputs):
    """{input number: 0..3} -> the 11-byte DID 51 / SDID 52 payload.

    Input 0 is the monitor tally in byte 0, which has no camera ID.
    """
    d = bytearray(11)
    d[0] = inputs.get(0, 0)
    for n, v in inputs.items():
        if n:
            d[1 + (n - 1) // 2] |= v << (4 if n % 2 == 0 else 0)
    return bytes(d)


def ulaw(v):
    """16-bit sample -> G.711 mu-law byte."""
    sign, v = (0x80, -v) if v < 0 else (0, v)
    v = min(v, 32635) + 132
    e = v.bit_length() - 8
    return ~(sign | e << 4 | v >> (e + 3) & 15) & 0xff


def talkback_ts(audio, pts, cc, clock):
    """One TS packet with 20 ms (160 bytes) of mu-law audio on PID 0x101."""
    if clock:
        af = b'\x10' + struct.pack('>IBB', pts >> 1 & 0xffffffff, (pts & 1) << 7 | 0x7e, 0) + b'\xff' * 2
    else:
        af = b'\0' + b'\xff' * 8
    stamp = bytes([0x21 | pts >> 29 & 14, pts >> 22 & 255, pts >> 14 & 254 | 1, pts >> 7 & 255, pts << 1 & 254 | 1])
    return bytes([0x47, 0x41, 1, 0x30 | cc, 9]) + af + bytes.fromhex('000001c000a8808005') + stamp + audio


def load_wav(path):
    """Read a 16-bit WAV as 8 kHz mono mu-law."""
    with wave.open(path) as w:
        if w.getsampwidth() != 2:
            raise SystemExit('Talkback file must be a 16-bit WAV')
        n, rate = w.getnchannels(), w.getframerate()
        x = array.array('h', w.readframes(w.getnframes()))
    x = [sum(x[i:i + n]) // n for i in range(0, len(x) - n + 1, n)]
    step = rate / 8000                          # average each block to limit aliasing
    out = []
    for i in range(int(len(x) / step)):
        part = x[int(i * step):max(int((i + 1) * step), int(i * step) + 1)]
        out.append(ulaw(sum(part) // len(part)))
    return bytes(out)


def tone():
    return bytes(ulaw(round(8000 * math.sin(2 * math.pi * 440 * i / 8000))) for i in range(16000))


def camera_command(camera, name, value=0):
    """DID 51 / SDID 53 payload for one command. Camera 255 is all cameras."""
    if name == 'record':                        # exactly as a real bridge sends it
        return bytes([camera, 5, 0, 0xff, 10, 1, 1, 0, value])
    if name == 'iris':                          # f-number -> aperture value, 5.11 fixed point
        body = bytes([0, 2, 128, 0]) + struct.pack('<h', round(2 * math.log2(value) * 2048))
    else:
        body = bytes([1, 13, 1, 0]) + struct.pack('b', round(value))
    return (bytes([camera, len(body), 0, 0]) + body).ljust(12, b'\0')


class Controls:
    """Current tally and camera settings, changed by text commands."""
    def __init__(self):
        self.inputs, self.settings, self.pending = {}, {}, []

    def apply(self, text):
        """Return a description of what changed, or None if not understood."""
        w = text.split()
        if w == ['off']:
            self.inputs.clear()
            return 'tally ' + tally_bytes(self.inputs).hex(' ')
        if len(w) < 2 or not (w[0] == 'all' or w[0].isdigit() and 1 <= int(w[0]) <= 20):
            return None
        n = 0 if w[0] == 'all' else int(w[0])
        cam = n or 255
        if len(w) == 2 and w[1] in STATES:
            self.inputs[n] = STATES[w[1]]
            return 'tally ' + tally_bytes(self.inputs).hex(' ')
        if len(w) == 2 and w[1] in ('record', 'stop'):
            msg = camera_command(cam, 'record', 2 if w[1] == 'record' else 0)
        elif len(w) == 3 and w[1] in ('iris', 'gain'):
            try:
                v = float(w[2])
            except ValueError:
                return None
            lo, hi = (1, 64) if w[1] == 'iris' else (-12, 36)
            if not lo <= v <= hi:
                return None
            msg = camera_command(cam, w[1], v)
            self.settings[cam, w[1]] = msg      # repeated, as a real bridge does
        else:
            return None
        self.pending.append(msg)
        return 'camera ' + msg.hex(' ')


def anc_ts(line, did, sdid, data, cc):
    """One TS packet carrying one short SDI ancillary message."""
    msg = struct.pack('<HBB', line, did, sdid) + data
    pes = b'\0\0\1\xfd' + struct.pack('>H', 8 + len(msg)) + bytes.fromhex('8080052100010001') + msg
    n = 183 - len(pes)
    if n < 7:
        raise ValueError('message too long for one packet')
    pcr = bytes.fromhex('10000000007e00')
    return bytes([0x47, 0x41, 0, 0x30 | cc, n]) + pcr.ljust(n, b'\xff') + pes


class Session:
    def __init__(self, sock, addr, peer, isn, t0):
        self.sock, self.addr, self.peer, self.t0 = sock, addr, peer, t0
        self.id = int.from_bytes(os.urandom(4), 'big') & 0x3fffffff | 1
        self.seq, self.msg = isn, 1             # what we send
        self.next, self.missing = isn, {}       # what we receive
        self.sent = collections.OrderedDict()
        self.ackno = self.packets = self.octets = self.lost = 0
        self.seen, self.reply = time.time(), None

    def ts(self):
        return int((time.time() - self.t0) * 1e6) & 0xffffffff

    def raw(self, p):
        try:
            self.sock.sendto(p, self.addr)
        except (BlockingIOError, ConnectionResetError):
            pass

    def control(self, kind, info=0, body=b'\0\0\0\0'):
        self.raw(struct.pack('>4I', 0x80000000 | kind << 16, info, self.ts(), self.peer) + body)

    def data(self, body):
        p = struct.pack('>4I', self.seq, 0xe0000000 | self.msg, self.ts(), self.peer) + body
        self.sent[self.seq] = p
        if len(self.sent) > 512:
            self.sent.popitem(last=False)
        self.seq = (self.seq + 1) & SEQ
        self.msg = self.msg % 0x3ffffff + 1
        self.raw(p)

    def ack(self):
        now = time.time()
        for s in [s for s, t in self.missing.items() if now - t > .15]:
            del self.missing[s]                 # too late to be useful, as in SRT
            self.lost += 1
        upto = next(iter(self.missing), self.next)
        self.ackno += 1
        self.control(2, self.ackno, struct.pack('>7I', upto, 1000, 500, 8192, 2000, 10000, 3000000))

    def receive(self, p):
        """Handle one packet; return False when the peer closes."""
        self.seen = time.time()
        a, b = struct.unpack('>II', p[:8])
        if not a >> 31:
            self.packets += 1
            self.octets += len(p) - 16
            gap = (a - self.next) & SEQ
            if gap < 1 << 30:
                if 0 < gap < 1000:
                    for i in range(gap):
                        self.missing[(self.next + i) & SEQ] = self.seen
                    last = (a - 1) & SEQ
                    self.control(3, 0, struct.pack('>I', last) if gap == 1 else
                                 struct.pack('>II', self.next | 1 << 31, last))
                self.next = (a + 1) & SEQ
            else:
                self.missing.pop(a, None)
            return True
        kind = a >> 16 & 0x7fff
        if kind == 1:
            self.control(1)
        elif kind == 2 and len(p) > 20:
            self.control(6, b)
        elif kind == 3:
            w = struct.unpack(f'>{len(p[16:]) // 4}I', p[16:16 + len(p[16:]) // 4 * 4])
            i = 0
            while i < len(w):
                lo = hi = w[i] & SEQ
                if w[i] >> 31 and i + 1 < len(w):
                    i += 1
                    hi = w[i]
                for k in range(min((hi - lo) & SEQ, 511) + 1):
                    if q := self.sent.get((lo + k) & SEQ):
                        self.raw(q[:4] + bytes([q[4] | 4]) + q[5:])
                i += 1
        elif kind == 5:
            return False
        return True


class Bridge:
    def __init__(self, listen, port, bmos=True):
        self.bmos = bmos
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
        self.sock.bind((listen, port))
        self.sock.setblocking(False)
        self.cookies, self.session, self.t0 = {}, None, time.time()

    def handshake(self, p, addr):
        if len(p) < 64:
            return
        ver, enc, ext, isn, mtu, flow, kind, peer, cookie = struct.unpack('>IHHIIIiII', p[16:48])
        ip = socket.inet_aton(self.sock.getsockname()[0])[::-1].ljust(16, b'\0')

        def reply(sock_id, ext, kind, cookie, tail=b''):
            ts = int((time.time() - self.t0) * 1e6) & 0xffffffff
            return (struct.pack('>4I', 0x80000000, 0, ts, peer) +
                    struct.pack('>IHHIIIiII', 5, 0, ext, isn, 1500, 8192, kind, sock_id, cookie) + ip + tail)
        if kind == 1:
            c = self.cookies.setdefault(addr, int.from_bytes(os.urandom(4), 'big') | 1)
            self.sock.sendto(reply(peer, 0x4a17, 1, c), addr)
            return
        if kind != -1 or ver != 5 or cookie != self.cookies.get(addr):
            print(f'Ignored handshake type {kind} version {ver}', flush=True)
            return
        s = self.session
        if s and s.addr == addr and s.peer == peer:
            s.raw(s.reply)                      # our reply was lost: repeat it
            return
        if enc:
            print('Encoder asked for encryption: clear the passphrase', flush=True)
            return
        o, exts = 64, {}
        while o + 4 <= len(p):
            t, n = struct.unpack('>HH', p[o:o + 4])
            exts[t] = p[o + 4:o + 4 + 4 * n]
            o += 4 + 4 * n
        if len(exts.get(1, b'')) < 12:
            return
        _, flags, rcv, snd = struct.unpack('>IIHH', exts[1][:12])
        tail = struct.pack('>HHIIHH', 2, 3, 0x00010500, flags, snd, rcv)
        if self.bmos and 0xbd01 in exts:
            tail += struct.pack('>HH', 0xbd01, 4) + BMOS
        s = self.session = Session(self.sock, addr, peer, isn, self.t0)
        s.reply = reply(s.id, 1, -1, 0, tail)
        s.raw(s.reply)
        print(f'CONNECTED {addr[0]}:{addr[1]}, 0xBD01 ' + ('sent' if 0xbd01 in exts and self.bmos else 'not sent'), flush=True)

    def poll(self, timeout):
        if not select.select([self.sock], [], [], timeout)[0]:
            return
        for _ in range(256):
            try:
                p, addr = self.sock.recvfrom(65535)
            except BlockingIOError:
                return
            except ConnectionResetError:
                continue
            if len(p) < 16:
                continue
            s = self.session
            if p[:2] == b'\x80\0':
                self.handshake(p, addr)
            elif s and addr == s.addr and struct.unpack('>I', p[12:16])[0] == s.id:
                if not s.receive(p):
                    print('Encoder closed the connection', flush=True)
                    self.session = None

    def close(self):
        if self.session:
            self.session.control(5)
        self.sock.close()


def run(a):
    br, ctl, lines = Bridge(a.listen, a.port, not a.no_bmos), Controls(), queue.Queue()
    steps = DEMO if a.demo else [(f'{a.input} {x}', t) for x, t in PATTERN] if a.pattern else []
    threading.Thread(target=lambda: [lines.put(x.strip().lower()) for x in sys.stdin], daemon=True).start()
    talk = a.talkback is not None
    clip = load_wav(a.talkback) if a.talkback else b''
    audio, pts, talk_cc, next_talk = b'', 0, 0, 0
    print(f'Waiting for an encoder at srt://{a.listen}:{a.port}', flush=True)
    start = time.time()
    current, step, step_end = None, -1, 0
    cc, psi_cc, frame, last = 0, 0, 0, (0, 0)
    next_ack = next_frame = next_stat = next_refresh = 0
    try:
        while True:
            br.poll(.002)
            now, s = time.time(), br.session
            while not lines.empty():
                text = lines.get()
                if text == 'quit':
                    return
                if text in ('tone', 'play'):
                    if not talk or text == 'play' and not clip:
                        print('Start with --talkback' + (' FILE.wav' if text == 'play' else ''), flush=True)
                        continue
                    audio = tone() if text == 'tone' else clip
                    print(f'talkback {len(audio) / 8000:.1f} s', flush=True)
                    continue
                if text:
                    print(ctl.apply(text) or 'Try: 1 program | all preview | 1 iris 5.6 | all gain 6 | '
                          '1 record | 1 stop | off | quit', flush=True)
            if not s:
                continue
            if s is not current:
                current, step, step_end = s, -1, 0
                cc = psi_cc = frame = 0
                last, next_ack, next_frame, next_stat = (0, 0), now, now, now + 1
                next_refresh, next_talk = now + 5, now
                pts, talk_cc = 0, 0
            if now - s.seen > 5:
                print('Encoder went silent', flush=True)
                br.session = None
                continue
            if now >= next_ack:
                next_ack = now + .01
                s.ack()
            if steps and now >= step_end and not (a.demo and step == len(steps) - 1):
                step = (step + 1) % len(steps)
                text, hold = steps[step]
                step_end = now + hold
                print(f'{now - start:7.2f} {text:14} {ctl.apply(text)}', flush=True)
                if a.demo and step == len(steps) - 1:
                    print('DEMO FINISHED', flush=True)
            if talk and now >= next_talk:
                next_talk = max(next_talk + .02, now - .1)
                chunk, audio = audio[:160].ljust(160, b'\xff'), audio[160:]
                s.data(talkback_ts(chunk, pts, talk_cc, pts // 1800 % 3 == 0))
                pts, talk_cc = (pts + 1800) & 0x1ffffffff, (talk_cc + 1) & 15
            if now >= next_refresh:
                next_refresh = now + 5
                ctl.pending += ctl.settings.values()
            while ctl.pending:
                s.data(anc_ts(16, 0x51, 0x53, ctl.pending.pop(0), cc))
                cc = (cc + 1) & 15
            if now >= next_frame:
                next_frame = max(next_frame + 1 / a.fps, now - .1)
                if frame % round(a.fps) == 0:
                    s.data(b''.join(x[:3] + bytes([0x10 | psi_cc]) + x[4:] for x in PSI))
                    psi_cc = (psi_cc + 1) & 15
                s.data(anc_ts(15, 0x51, 0x52, tally_bytes(ctl.inputs), cc))
                cc, frame = (cc + 1) & 15, frame + 1
            if now >= next_stat:
                if s.packets:
                    print(f'RECEIVING {(s.octets - last[0]) * 8 / (now - next_stat + (5 if last[1] else 1)) / 1e6:.1f} Mb/s '
                          f'packets={s.packets} lost={s.lost}', flush=True)
                last, next_stat = (s.octets, 1), now + 5
    except KeyboardInterrupt:
        pass
    finally:
        br.close()
        print('Stopped', flush=True)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--listen', default='192.168.0.18', help="this PC's address on the encoder's network")
    ap.add_argument('--port', type=int, default=1935)
    ap.add_argument('--fps', type=float, default=60000 / 1001)
    ap.add_argument('--input', type=int, default=1, choices=range(1, 21), metavar='1-20', help='input used by --pattern')
    ap.add_argument('--pattern', action='store_true')
    ap.add_argument('--talkback', nargs='?', const='', metavar='FILE.wav', help='send talkback; silent until "tone" or "play"')
    ap.add_argument('--demo', action='store_true')
    ap.add_argument('--no-bmos', action='store_true', help='leave the 0xBD01 extension out of the handshake reply')
    run(ap.parse_args())
