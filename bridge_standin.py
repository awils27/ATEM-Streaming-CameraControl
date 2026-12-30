"""Stand-in for an ATEM Streaming Bridge: accepts a Web Presenter's SRT stream
and sends it tally that we choose. No bridge or ATEM needed. Video is discarded.

  python bridge_standin.py              control tally by typing
  python bridge_standin.py --pattern    loop through a test pattern

Set the Web Presenter to "Custom URL H.264", srt://<this PC>:1935. Then type:
  1 program | 1 preview | 1 both | 1 off | off (all inputs) | quit
"""
import argparse, collections, os, queue, select, socket, struct, sys, threading, time

STATES = {'off': 0, 'program': 1, 'preview': 2, 'both': 3}
PATTERN = [('off', 4), ('program', 4), ('preview', 4)] + [('off', .5), ('program', .5)] * 3
BMOS = bytes.fromhex('424d4f53 01000100 0d000000 e2000000')   # sent by a real bridge
PSI = [bytes.fromhex(h).ljust(188, b'\xff') for h in (
    '47400010 0000b00d0001c300000001f000b41fd490',
    '47500010 0002b0120001c10000e100f00080e100f0000105ea77',
    '47401110 0042f0160001c100000001ff0001fc80054803010000 26a145b0')]
SEQ = 0x7fffffff


def tally_bytes(inputs):
    """{input number: 0..3} -> the 11-byte DID 51 / SDID 52 payload."""
    d = bytearray(11)
    for n, v in inputs.items():
        d[1 + (n - 1) // 2] |= v << (4 if n % 2 == 0 else 0)
    return bytes(d)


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
    br, inputs, lines = Bridge(a.listen, a.port, not a.no_bmos), {}, queue.Queue()
    threading.Thread(target=lambda: [lines.put(x.strip().lower()) for x in sys.stdin], daemon=True).start()
    print(f'Waiting for an encoder at srt://{a.listen}:{a.port}', flush=True)
    start = time.time()
    current, step, step_end = None, -1, 0
    cc, psi_cc, frame, last = 0, 0, 0, (0, 0)
    next_ack = next_frame = next_stat = 0
    try:
        while True:
            br.poll(.002)
            now, s = time.time(), br.session
            while not lines.empty():
                w = lines.get().split()
                if w == ['quit']:
                    return
                if w == ['off']:
                    inputs.clear()
                elif len(w) == 2 and w[0].isdigit() and 1 <= int(w[0]) <= 20 and w[1] in STATES:
                    inputs[int(w[0])] = STATES[w[1]]
                elif w:
                    print('Try: 1 program | 1 preview | 1 both | 1 off | off | quit', flush=True)
                    continue
                print('tally', tally_bytes(inputs).hex(' '), flush=True)
            if not s:
                continue
            if s is not current:
                current, step, step_end = s, -1, 0
                cc = psi_cc = frame = 0
                last, next_ack, next_frame, next_stat = (0, 0), now, now, now + 1
            if now - s.seen > 5:
                print('Encoder went silent', flush=True)
                br.session = None
                continue
            if now >= next_ack:
                next_ack = now + .01
                s.ack()
            if a.pattern and now >= step_end:
                step = (step + 1) % len(PATTERN)
                name, hold = PATTERN[step]
                step_end = now + hold
                inputs[a.input] = STATES[name]
                print(f'{now - start:7.2f} input {a.input} {name}', flush=True)
            if now >= next_frame:
                next_frame = max(next_frame + 1 / a.fps, now - .1)
                if frame % round(a.fps) == 0:
                    s.data(b''.join(x[:3] + bytes([0x10 | psi_cc]) + x[4:] for x in PSI))
                    psi_cc = (psi_cc + 1) & 15
                s.data(anc_ts(15, 0x51, 0x52, tally_bytes(inputs), cc))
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
    ap.add_argument('--no-bmos', action='store_true', help='leave the 0xBD01 extension out of the handshake reply')
    run(ap.parse_args())
