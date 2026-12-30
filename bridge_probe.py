"""Connect to an ATEM Streaming Bridge as a minimal encoder and report what it
sends back for different 0xBD01 feature flags. No video is sent.

  python bridge_probe.py                      compare the standard cases
  python bridge_probe.py --case 18fa 280d     try one pair of flags (hex)
  python bridge_probe.py --case none          leave the extension out

The bridge must be idle: take other encoders off air first.
"""
import argparse, collections, os, re, socket, struct, time, uuid
from bridge_standin import Session
from srt_tally_proxy import Ancillary, camera, parse, tally

CASES = [('no extension', None), ('Web Presenter flags', (0x18fa, 0x280d)), ('Mini Pro flags', (0x0872, 0x080d)),
         ('both zero', (0, 0)), ('first only', (0x18fa, 0)), ('second only', (0, 0x280d)), ('all 16 bits', (0xffff, 0xffff))]


def status(bridge):
    s, b = socket.create_connection((bridge, 9977), 4), b''
    s.settimeout(1.5)
    try:
        while b'END PRELUDE' not in b and (d := s.recv(65536)):
            b += d
    except socket.timeout:
        pass
    s.close()
    m = re.search(rb'STREAM STATE:\nStatus: (.*)', b)
    return m[1].decode() if m else 'unknown'


def probe(a, flags, stream_id=True, video=None):
    """Hold one connection open and return a dict of what came back.

    video: optional list of (seconds, transport stream bytes) to send."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.connect((a.bridge, a.port))
    s.settimeout(1)
    t0, isn = time.time(), int.from_bytes(os.urandom(4), 'big') & 0x3fffffff
    me = int.from_bytes(os.urandom(4), 'big') & 0x3fffffff | 1
    ip = socket.inet_aton(s.getsockname()[0])[::-1].ljust(16, b'\0')

    def hello(ver, ext, kind, cookie, tail=b''):
        s.send(struct.pack('>4I', 0x80000000, 0, int((time.time() - t0) * 1e6), 0) +
               struct.pack('>IHHIIIiII', ver, 0, ext, isn, 1500, 8192, kind, me, cookie) + ip + tail)
        while True:
            p = parse(s.recv(2000))
            if p and p['kind'] == 'handshake':
                return p
    try:
        r = hello(4, 2, 1, 0)
        cookie = struct.unpack('>I', r['body'][28:32])[0]
        tail = struct.pack('>HHIIHH', 1, 3, 0x00010500, 0xbf, 9, 37)
        if stream_id:
            sid = f'#!::bmd_uuid={uuid.uuid4()},bmd_name=Probe'.encode()
            sid = sid.ljust((len(sid) + 3) & ~3, b'\0')
            tail += struct.pack('>HH', 5, len(sid) // 4) + b''.join(sid[i:i + 4][::-1] for i in range(0, len(sid), 4))
        if flags is not None:
            tail += struct.pack('>HH', 0xbd01, 6) + b'BMOS' + struct.pack('<HHIIHHI', 1, 1, *flags, 2, 1, 1360)
        r = hello(5, 5 if stream_id or flags is not None else 1, -1, cookie, tail)
    except (socket.timeout, ConnectionResetError) as e:
        s.close()
        return dict(error=f'no handshake reply ({type(e).__name__})')
    if r['hstype'] != -1:
        s.close()
        return dict(error=f"rejected, code {r['hstype']}")
    raw, reply, o = r['body'], None, 48
    while o + 4 <= len(raw):
        et, n = struct.unpack('>HH', raw[o:o + 4])
        if et == 0xbd01:
            reply = raw[o + 4:o + 4 + 4 * n]
        o += 4 + 4 * n

    class Out:                                  # Session sends with sendto
        def sendto(self, p, addr):
            s.send(p)
    ses = Session(Out(), None, struct.unpack('>I', raw[24:28])[0], struct.unpack('>I', raw[8:12])[0], t0)
    rx, kinds, pids, states, cams, first = Ancillary(), collections.Counter(), collections.Counter(), [], set(), None
    start, nxt, closed, sent = time.time(), 0, False, 0
    peer, video = raw[24:28], video or []
    s.settimeout(.005)
    while time.time() - start < a.seconds and not closed:
        while sent < len(video) and time.time() - start >= video[sent][0]:
            s.send(struct.pack('>III', (isn + sent) & 0x7fffffff, 0xe0000000 | (sent + 1) & 0x3ffffff,
                               int((time.time() - t0) * 1e6)) + peer + video[sent][1])
            sent += 1
        if time.time() >= nxt:
            nxt = time.time() + .01
            ses.ack()
        try:
            p = s.recv(2000)
        except socket.timeout:
            continue
        except ConnectionResetError:
            break
        if len(p) < 16 or p[:2] == b'\x80\0':
            continue
        if p[:2] == b'\x80\2':                   # answer the bridge's ACK
            s.send(b'\x80\6\0\0' + p[4:8] + struct.pack('>I', int((time.time() - t0) * 1e6)) + peer)
        closed = not ses.receive(p)
        if p[0] & 128:
            continue
        for i in range(16, len(p) - 187, 188):
            pids[hex((p[i + 1] & 31) << 8 | p[i + 2])] += 1
        for line, did, sdid, data in rx.feed(p[16:]):
            first = first or time.time() - start
            kinds[f'{did:02x}/{sdid:02x}'] += 1
            if (did, sdid) == (0x51, 0x52) and (not states or states[-1] != data):
                states.append(data)
            if (did, sdid) == (0x51, 0x53):
                cams |= {c[0] for c in camera(data)}
    held = time.time() - start
    ses.control(5)
    s.close()
    return dict(reply=reply, kinds=dict(kinds), pids=dict(pids), states=states, cams=sorted(cams), held=held, closed=closed, sent=sent)


def show(name, flags, r):
    f = 'none' if flags is None else f'{flags[0]:04x} {flags[1]:04x}'
    if 'error' in r:
        print(f'{name:20} sent {f:10} {r["error"]}', flush=True)
        return
    words = 'none' if r['reply'] is None else r['reply'][4:].hex(' ', 4)
    k = r['kinds']
    print(f"{name:20} sent {f:10} reply [{words}] tally {k.get('51/52', 0):4} camera control {k.get('51/53', 0):3} "
          f"other { {x: n for x, n in k.items() if x not in ('51/52', '51/53')} } PIDs {r['pids']} held {r['held']:.1f}s"
          f"{' CLOSED BY BRIDGE' if r['closed'] else ''} last {tally(r['states'][-1]) or 'off' if r['states'] else '-'}", flush=True)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bridge', default='192.168.0.32')
    ap.add_argument('--port', type=int, default=1935)
    ap.add_argument('--seconds', type=float, default=6)
    ap.add_argument('--case', nargs='+', action='append', metavar='HEX')
    ap.add_argument('--force', action='store_true', help='skip the check that the bridge is idle')
    a = ap.parse_args()
    if not a.force and (st := status(a.bridge)) in ('Streaming', 'unknown'):
        raise SystemExit(f'Bridge status is {st}: take the encoder off air first')
    cases = [('custom', None if c == ['none'] else tuple(int(x, 16) for x in c)) for c in a.case] if a.case else CASES
    for name, flags in cases:
        show(name, flags, probe(a, flags))
        time.sleep(1.5)
