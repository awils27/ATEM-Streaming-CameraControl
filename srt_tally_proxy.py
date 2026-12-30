"""Transparent SRT relay and recorder for ATEM Streaming Bridge tally research.

  python srt_tally_proxy.py relay                 relay + record to captures/
  python srt_tally_proxy.py report FILE.pcap      summarise the return path

While relaying, type a label and press Enter at each cut (program / preview /
off). Labels are saved beside the capture. Ctrl+C or "quit" stops.
Captures contain the SRT stream ID (possibly the stream key): keep them private.
"""
import argparse, collections, datetime, json, os, queue, select, socket, struct, sys, threading, time

CTRL = {0: 'handshake', 1: 'keepalive', 2: 'ack', 3: 'nak', 4: 'congestion',
        5: 'shutdown', 6: 'ackack', 7: 'dropreq', 8: 'peererror', 0x7fff: 'user'}


def parse(p):
    """Return a dict describing an SRT packet, or None."""
    if len(p) < 16:
        return None
    a, b, ts, dst = struct.unpack('>4I', p[:16])
    if a >> 31:
        t = (a >> 16) & 0x7fff
        d = dict(kind=CTRL.get(t, f'ctrl{t}'), sub=a & 0xffff, ts=ts, dst=dst, body=p[16:])
        if t == 0 and len(p) >= 64:
            ver, enc, ext = struct.unpack('>IHH', p[16:24])
            d.update(ver=ver, enc=enc, ext=ext, hstype=struct.unpack('>i', p[36:40])[0], exts=[])
            o = 64
            while ver >= 5 and o + 4 <= len(p) and d['hstype'] == -1:
                et, n = struct.unpack('>HH', p[o:o + 4])
                d['exts'].append((et, n * 4))
                o += 4 + n * 4
        return d
    return dict(kind='data', seq=a, msg=b & 0x3ffffff, retx=(b >> 26) & 1,
                key=(b >> 27) & 3, ts=ts, dst=dst, body=p[16:])


class Ancillary:
    """Reassemble SDI ancillary messages from the bridge's return MPEG-TS.

    Each message is one PES packet (stream ID 0xFD) that may span TS packets. It
    holds a little-endian SDI line number, DID, SDID and the ancillary data.
    """
    def __init__(self):
        self.buf, self.cc, self.errors = None, None, 0

    def feed(self, payload):
        """Yield (line, DID, SDID, data) for each message completed by payload."""
        for i in range(0, len(payload) - 187, 188):
            ts = payload[i:i + 188]
            if ts[0] != 0x47 or (ts[1] & 0x1f) << 8 | ts[2] != 0x100 or not ts[3] & 0x10:
                continue
            cc = ts[3] & 15
            if self.cc is not None and cc != (self.cc + 1) & 15:
                self.errors += 1
                self.buf = None
            self.cc = cc
            body = ts[4 + (1 + ts[4] if ts[3] & 0x20 else 0):]
            if ts[1] & 0x40:
                if self.buf is not None:
                    self.errors += 1      # previous message never completed
                self.buf = body
            elif self.buf is not None:
                self.buf += body
            b = self.buf
            if b is None or len(b) < 9:
                continue
            end = 6 + int.from_bytes(b[4:6], 'big')
            if b[:4] != b'\0\0\1\xfd':
                self.buf = None
                self.errors += 1
            elif len(b) >= end:
                self.buf = None
                m = b[9 + b[8]:end]
                if len(m) >= 4:
                    yield int.from_bytes(m[:2], 'little'), m[2], m[3], m[4:]


CAMERA = {(0, 0): 'focus', (0, 2): 'iris (AV)', (0, 3): 'iris normalised', (0, 5): 'auto iris',
          (1, 1): 'gain (legacy)', (1, 2): 'white balance K, tint', (1, 5): 'exposure us',
          (1, 8): 'sharpening', (1, 11): 'shutter angle', (1, 12): 'shutter speed',
          (1, 13): 'gain dB', (1, 14): 'ISO', (1, 16): 'ND filter', (4, 4): 'colour bars', (10, 1): 'transport mode',
          (8, 0): 'lift', (8, 1): 'gamma', (8, 2): 'gain wheel', (8, 3): 'offset',
          (8, 4): 'contrast', (8, 5): 'luma mix', (8, 6): 'hue/saturation'}


def camera(data):
    """Decode DID 51 / SDID 53 into (camera, category, parameter, type, op, values)."""
    o = 0
    while o + 4 <= len(data):
        dest, n, cmd = data[o], data[o + 1], data[o + 2]
        b = data[o + 4:o + 4 + n]
        if len(b) < n or (cmd == 0 and n < 4):
            raise ValueError(f'bad block at {o}: {data[o:].hex(" ")}')
        if cmd == 0:
            v, t = b[4:], b[2]
            size = {0: 1, 1: 1, 2: 2, 3: 4, 4: 8, 128: 2}.get(t)
            vals = v.hex(' ') if not size else [int.from_bytes(v[k:k + size], 'little', signed=True)
                                                for k in range(0, len(v) - size + 1, size)]
            if t == 128:
                vals = [round(x / 2048, 4) for x in vals]
            yield dest, b[0], b[1], t, b[3], vals
        o += (4 + n + 3) & ~3


def tally(data):
    """Decode DID 51 / SDID 52: byte 0 is monitor tally, then 4 bits per input."""
    names = {1: 'PROGRAM', 2: 'preview', 3: 'PROGRAM+preview'}
    out = {'monitor': names[data[0] & 3]} if data and data[0] & 3 else {}
    for i, b in enumerate(data[1:]):
        for n, v in ((2 * i + 1, b & 3), (2 * i + 2, b >> 4 & 3)):
            if v:
                out[n] = names[v]
    return out


class Pcap:
    """Raw-IP pcap with synthetic IPv4/UDP headers, readable by Wireshark."""
    def __init__(self, path):
        self.f = open(path, 'xb', buffering=1 << 20)
        self.f.write(struct.pack('<IHHiIII', 0xa1b2c3d4, 2, 4, 0, 0, 65535, 101))

    def write(self, t, src, dst, data, snap=None):
        n = len(data)
        cut = data if snap is None else data[:snap]
        ip = struct.pack('>BBHHHBBH4s4s', 0x45, 0, 28 + n, 0, 0, 64, 17, 0,
                         socket.inet_aton(src[0]), socket.inet_aton(dst[0]))
        s = sum(struct.unpack('>10H', ip))
        s = (s & 0xffff) + (s >> 16)
        s = ~((s & 0xffff) + (s >> 16)) & 0xffff
        ip = ip[:10] + struct.pack('>H', s) + ip[12:]
        udp = struct.pack('>4H', src[1], dst[1], 8 + n, 0)
        us = int(t * 1e6)
        self.f.write(struct.pack('<4I', us // 10**6, us % 10**6, 28 + len(cut), 28 + n) + ip + udp + cut)


def read_pcap(path):
    with open(path, 'rb') as f:
        f.read(24)
        while len(h := f.read(16)) == 16:
            s, us, cap, orig = struct.unpack('<4I', h)
            d = f.read(cap)
            if len(d) < cap:
                return
            sp, dp = struct.unpack('>HH', d[20:24])
            yield s + us / 1e6, (socket.inet_ntoa(d[12:16]), sp), (socket.inet_ntoa(d[16:20]), dp), d[28:], orig - 28


def udp_socket(addr):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8 << 20)
    s.bind(addr)
    s.setblocking(False)
    return s


def add_features(p, flags):
    """Add a Blackmagic stream ID and 0xBD01 feature list to an encoder's SRT
    handshake if it has none, as a Web Presenter or ATEM Mini would send."""
    if len(p) < 64 or p[:2] != b'\x80\0' or p[36:40] != b'\xff' * 4:
        return p
    have, o = set(), 64
    while o + 4 <= len(p):
        et, n = struct.unpack('>HH', p[o:o + 4])
        have.add(et)
        o += 4 + 4 * n
    ext = b''
    if 5 not in have:
        sid = b'#!::bmd_uuid=00000000-0000-4000-8000-000000000001,bmd_name=Relay'
        sid = sid.ljust((len(sid) + 3) & ~3, b'\0')
        ext += struct.pack('>HH', 5, len(sid) // 4) + b''.join(sid[i:i + 4][::-1] for i in range(0, len(sid), 4))
    if 0xbd01 not in have:
        ext += struct.pack('>HH', 0xbd01, 6) + b'BMOS' + struct.pack('<HHIIHHI', 1, 1, *flags, 2, 1, 1360)
    return p[:22] + struct.pack('>H', struct.unpack('>H', p[22:24])[0] | 4) + p[24:] + ext


def drop_features(p):
    """Remove the 0xBD01 reply, which the encoder did not ask for."""
    if len(p) < 64 or p[:2] != b'\x80\0' or p[36:40] != b'\xff' * 4:
        return p
    out, o = p[:64], 64
    while o + 4 <= len(p):
        et, n = struct.unpack('>HH', p[o:o + 4])
        if et != 0xbd01:
            out += p[o:o + 4 + 4 * n]
        o += 4 + 4 * n
    return out


def fix_markers(p):
    """Clear the MPEG-TS random access flag on packets that start a PES but hold
    no H.264 SPS or keyframe. The Blackmagic Camera app sets it on every frame,
    which locks up an ATEM Streaming Bridge."""
    if len(p) < 204 or p[0] & 128:
        return p
    q = None
    for i in range(16, len(p) - 187, 188):
        x = p[i:i + 188]
        if x[0] == 0x47 and x[1] & 0x40 and x[3] & 0x20 and x[4] and x[5] & 0x40:
            if b'\0\0\1\xe0' in x and not any(n[:1] and n[0] & 31 in (5, 7) for n in x.split(b'\0\0\1')[2:]):
                q = q or bytearray(p)
                q[i + 5] &= 0xbf
    return bytes(q) if q else p


def set_latency(p, ms):
    """Raise the latency in an SRT handshake request or response to at least ms."""
    if len(p) < 64 or p[:2] != b'\x80\0' or p[36:40] != b'\xff' * 4:
        return p
    q, o = bytearray(p), 64
    while o + 4 <= len(p):
        et, n = struct.unpack('>HH', p[o:o + 4])
        if et in (1, 2) and n >= 3:
            rx, tx = struct.unpack('>HH', p[o + 12:o + 16])
            q[o + 12:o + 16] = struct.pack('>HH', max(rx, ms), max(tx, ms))
        o += 4 + 4 * n
    return bytes(q)


class VideoFilter:
    """Decide how much of each outgoing data packet to record.

    Everything is kept for the first seconds of a connection. After that, packets holding only
    the busiest MPEG-TS PID (the video) are cut to their headers, so any other
    data sent alongside the video is still recorded in full.
    """
    def __init__(self, seconds=3):
        self.pids, self.seconds, self.start, self.video = collections.Counter(), seconds, None, None

    def snap(self, t, p):
        found = {(p[i + 1] & 0x1f) << 8 | p[i + 2] for i in range(16, len(p) - 187, 188) if p[i] == 0x47}
        self.pids.update((p[i + 1] & 0x1f) << 8 | p[i + 2] for i in range(16, len(p) - 187, 188))
        self.start = self.start or t
        if t - self.start < self.seconds:
            return None
        if self.video is None:
            self.video = {self.pids.most_common(1)[0][0]} if self.pids else set()
        return 16 if found <= self.video else None


def tcp_relay(a, port, base):
    """Forward one TCP port to the bridge, logging and saving what is sent."""
    srv = socket.socket()
    try:
        if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        srv.bind((a.listen, port))
        srv.listen()
    except OSError as e:
        print(f'TCP {port} not watched: {e.strerror}', flush=True)
        return
    print(f'Watching TCP {port}', flush=True)

    def copy(src, dst, path):
        total, end = 0, 'closed normally'
        with open(path, 'wb') as f, open(path[:-4] + '.times.jsonl', 'w') as log:
            try:
                while data := src.recv(65536):
                    t = time.time()
                    if total < 200 << 20:
                        f.write(data)
                    dst.sendall(data)           # blocks while the receiver is not reading
                    log.write(json.dumps([round(t, 4), len(data), round(time.time() - t, 4)]) + '\n')
                    f.flush()
                    log.flush()
                    total += len(data)
            except OSError as e:
                end = str(e)
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        print(f'TCP {port}: {total} bytes, {end}, saved {os.path.basename(path)}', flush=True)

    def serve():
        n = 0
        while True:
            c, addr = srv.accept()
            n += 1
            print(f'TCP {port} CONNECTION from {addr[0]}:{addr[1]}', flush=True)
            try:
                u = socket.create_connection((a.bridge, port), 5)
                u.settimeout(None)
            except OSError as e:
                print(f'TCP {port}: bridge refused: {e}', flush=True)
                c.close()
                continue
            for x, y, w in ((c, u, 'to-bridge'), (u, c, 'from-bridge')):
                threading.Thread(target=copy, args=(x, y, f'{base}.tcp{port}-{n}-{w}.bin'), daemon=True).start()
    threading.Thread(target=serve, daemon=True).start()


def relay(a):
    bridge, listen = (a.bridge, a.port), (a.listen, a.listen_port)
    front = udp_socket(listen)
    os.makedirs(a.out, exist_ok=True)
    base = os.path.join(a.out, datetime.datetime.now().strftime('tally-%Y%m%d-%H%M%S'))
    cap, marks = Pcap(base + '.pcap'), open(base + '.marks.jsonl', 'x', encoding='utf8')
    lines = queue.Queue()

    def reader():
        for line in sys.stdin:
            lines.put((time.time(), line.strip()))
    threading.Thread(target=reader, daemon=True).start()
    print(f'Relaying {listen[0]}:{listen[1]} -> {bridge[0]}:{bridge[1]}\nRecording {base}.pcap', flush=True)

    for port in a.tcp:
        tcp_relay(a, port, base)
    filt = {}              # client -> VideoFilter
    refs = None
    if a.simple_refs:
        from simple_refs import SimpleRefs
        refs = SimpleRefs()
    up, back = {}, {}      # client -> socket, socket -> client
    seen, count = {}, collections.Counter()
    start = last = time.time()
    try:
        while not a.seconds or time.time() - start < a.seconds:
            for s in select.select([front, *back], [], [], 0.2)[0]:
                for _ in range(256):
                    try:
                        data, src = s.recvfrom(65535)
                    except BlockingIOError:
                        break
                    except ConnectionResetError:   # Windows reports ICMP unreachable here
                        count['unreachable'] += 1
                        continue
                    t = time.time()
                    fwd = s is front
                    if fwd:
                        client = src
                        if client not in up:
                            up[client] = u = udp_socket((a.source, 0))
                            back[u] = client
                            seen[client] = t
                            filt[client] = VideoFilter(a.full_seconds)
                            print(f'Encoder connected from {client[0]}:{client[1]}', flush=True)
                        out, dst = up[client], bridge
                        seen[client] = t
                    else:
                        if src != bridge:
                            continue
                        client, out, dst = back[s], front, back[s]
                    if a.latency:
                        data = set_latency(data, a.latency)
                    if a.fix_markers and fwd:
                        data = fix_markers(data)
                    if refs and fwd:
                        data = refs.packet(data)
                    if a.add_features:
                        data = add_features(data, a.add_features) if fwd else drop_features(data)
                    try:
                        out.sendto(data, dst)
                    except (BlockingIOError, ConnectionResetError):
                        count['send_failed'] += 1
                    video = fwd and data and not data[0] & 0x80
                    cap.write(t, client if fwd else bridge, bridge if fwd else client, data, filt[client].snap(t, data) if video else None)
                    q = parse(data)
                    count[('>' if fwd else '<') + (q['kind'] if q else 'non-srt')] += 1
            while not lines.empty():
                t, text = lines.get()
                if text == 'quit':
                    return
                if text:
                    marks.write(json.dumps(dict(t=t, label=text)) + '\n')
                    marks.flush()
                    print('marked:', text, flush=True)
            now = time.time()
            if now - last >= 5:
                last = now
                cap.f.flush()
                print(' '.join(f'{k}={v}' for k, v in sorted(count.items())) or 'waiting for encoder', flush=True)
                for c in [c for c, t in seen.items() if now - t > 30]:
                    u = up.pop(c)
                    back.pop(u)
                    seen.pop(c)
                    u.close()
    except KeyboardInterrupt:
        pass
    finally:
        cap.f.close()
        marks.close()
        for s in (front, *back):
            s.close()
        print('PIDs to bridge:', {hex(k): v for k, v in sum((x.pids for x in filt.values()), collections.Counter()).items()})
        print('Stopped.', dict(count), '\nSaved', base + '.pcap', flush=True)


def report(a):
    marks, anc, rx = [], collections.Counter(), Ancillary()
    mp = a.file.removesuffix('.pcap') + '.marks.jsonl'
    if os.path.exists(mp):
        with open(mp, encoding='utf8') as f:
            marks = [json.loads(x) for x in f if x.strip()]
    kinds, keys, events, t0 = collections.Counter(), collections.Counter(), [], None
    for t, src, dst, data, _ in read_pcap(a.file):
        t0 = t0 or t
        fwd = dst == (a.bridge, a.port)
        arrow, p = '>' if fwd else '<', parse(data)
        if not p:
            kinds[arrow + 'non-srt'] += 1
            continue
        k = p['kind']
        kinds[arrow + k] += 1
        if k == 'handshake' and 'enc' in p:
            print(f"{t - t0:9.3f} {arrow} handshake v{p['ver']} type={p['hstype']} cipher={p['enc']} extensions={p['exts']}")
        elif k == 'data':
            keys[arrow + ('clear' if not p['key'] else 'encrypted')] += 1
            if not fwd:
                found = list(rx.feed(p['body']))
                for line, did, sdid, data in found:
                    anc[f'line {line} DID {did:02x} SDID {sdid:02x} ({len(data)} bytes)'] += 1
                    events.append((t, 'tally' if (did, sdid) == (0x51, 0x52) else f'anc {did:02x}/{sdid:02x}', data))
                if not found and p['body'][:1] != b'G':
                    events.append((t, 'data', p['body']))
        elif not fwd and k not in ('ack', 'nak', 'keepalive', 'ackack', 'handshake'):
            events.append((t, f"{k}/{p['sub']}", p['body']))
    print('\nPackets (> to bridge, < from bridge):', dict(kinds))
    print('Data payloads:', dict(keys))
    print('Ancillary messages from bridge:', dict(anc), f'reassembly errors: {rx.errors}')
    print(f'\nReturn-path packets of interest: {len(events)} (repeats collapsed)')
    rows = [(t, 'MARK', m) for t, m in ((m['t'], m['label']) for m in marks)] + events
    last, rep, shown = {}, 0, 0
    for t, k, body in sorted(rows, key=lambda r: r[0]):
        if k == 'MARK':
            print(f'{t - (t0 or t):9.3f} ===== {body} =====')
            continue
        if k == 'anc 51/53':
            items = [((d, c, q), f'camera {d} {CAMERA.get((c, q), "?")} [{c}.{q} type {ty} op {op}] = {v}')
                     for d, c, q, ty, op, v in camera(body)]
        elif k == 'tally':
            items = [(k, f'tally {body.hex(" ")}  {tally(body) or "off"}')]
        else:
            items = [(k, f'{k} len={len(body)} {body[:96].hex(" ")}')]
        for key, text in items:
            if last.get(key) == text:
                rep += 1
                continue
            last[key] = text
            shown += 1
            if shown <= a.limit:
                print(f'{t - t0:9.3f} {text}')
    print(f'{shown} distinct changes, {rep} repeats' + (f'; first {a.limit} shown' if shown > a.limit else ''))


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bridge', default='192.168.0.32')
    ap.add_argument('--port', type=int, default=1935)
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('relay')
    r.add_argument('--listen', default='192.168.0.18')
    r.add_argument('--listen-port', type=int, default=1935)
    r.add_argument('--source', default='0.0.0.0', help='local address used towards the bridge')
    r.add_argument('--out', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'captures'))
    r.add_argument('--seconds', type=float, default=0, help='stop automatically')
    r.add_argument('--tcp', type=int, nargs='*', default=[], metavar='PORT', help='also relay and record these TCP ports')
    r.add_argument('--add-features', type=lambda x: int(x, 16), nargs=2, metavar='HEX',
                   help='add a stream ID and these feature flags to encoders that send none, e.g. 0872 080d')
    r.add_argument('--full-seconds', type=float, default=3, help='record whole video packets for this long per connection')
    r.add_argument('--fix-markers', action='store_true', help='mark only real keyframes as start points (Blackmagic Camera app)')
    r.add_argument('--simple-refs', action='store_true', help='remove long-term reference commands (Blackmagic Camera app)')
    r.add_argument('--latency', type=int, default=0, metavar='MS', help='raise the SRT latency to at least this')
    r.set_defaults(fn=relay)
    r = sub.add_parser('report')
    r.add_argument('file')
    r.add_argument('--limit', type=int, default=200)
    r.set_defaults(fn=report)
    a = ap.parse_args()
    a.fn(a)
