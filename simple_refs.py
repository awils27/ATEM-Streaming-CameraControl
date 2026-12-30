"""H.264 clean-up used by srt_tally_proxy.py relay --simple-refs."""


class _Bits:
    def __init__(self, data):
        self.s, self.p, self.out = ''.join(f'{x:08b}' for x in data), 0, []

    def u(self, n, keep=True):
        t = self.s[self.p:self.p + n]
        if len(t) < n:
            raise ValueError('header runs past the packet')
        self.p += n
        if keep:
            self.out.append(t)
        return int(t, 2) if n else 0

    def ue(self, keep=True):
        z = self.s.index('1', self.p) - self.p
        t = self.s[self.p:self.p + 2 * z + 1]
        self.p += 2 * z + 1
        if keep:
            self.out.append(t)
        return int(t, 2) - 1


def _escape(b):
    o, z = bytearray(), 0
    for c in b:
        if z >= 2 and c <= 3:
            o.append(3)
            z = 0
        o.append(c)
        z = z + 1 if c == 0 else 0
    return bytes(o)


class SimpleRefs:
    """Remove H.264 long-term reference commands from single-slice CABAC frames
    whose only reference is the previous frame, as the Blackmagic Camera app
    sends. Works packet by packet, so SRT resends get the same change."""
    def __init__(self):
        self.fmt, self.changed, self.skipped = None, 0, 0

    def sps(self, n):
        r = _Bits(n[1:].replace(b'\0\0\3', b'\0\0'))
        prof = r.u(8)
        r.u(16), r.ue()
        if prof in (66, 77, 88):
            fn = r.ue() + 4
            if r.ue() == 0:
                self.fmt = fn, r.ue() + 4

    def slice(self, n):
        """Return the slice NAL with a plain header, or None if unchanged."""
        if not self.fmt or not n[0] >> 5 & 3:
            return None
        kind, raw = n[0] & 31, n[1:].replace(b'\0\0\3', b'\0\0')
        r = _Bits(raw)
        r.ue()
        st = r.ue() % 5
        r.ue(), r.u(self.fmt[0])
        if kind == 5:
            r.ue()
        r.u(self.fmt[1])
        hit = False
        if st == 0:
            if r.u(1):
                r.ue()
            if r.u(1, False):
                hit = True
                while r.ue(False) != 3:
                    r.ue(False)
            r.out.append('0')
        elif st != 2:
            return None
        if kind == 5:
            r.u(1)
            hit |= bool(r.u(1, False))
        elif r.u(1, False):
            hit = True
            while op := r.ue(False):
                if op != 5:
                    r.ue(False)
                if op == 3:
                    r.ue(False)
        if not hit:
            return None
        r.out.append('0')
        if st != 2:
            r.ue()                              # cabac_init_idc
        r.ue()                                  # slice_qp_delta
        if r.ue() != 1:                         # deblocking (PPS control flag set)
            r.ue(), r.ue()
        bits = ''.join(r.out)
        bits += '1' * (-len(bits) % 8)
        return n[:1] + _escape(bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8)) + raw[(r.p + 7) // 8:])

    def ts(self, x):
        at = 5 + x[4] if x[3] & 0x20 else 4
        y = x[at:]
        if not x[1] & 0x40 or y[:4] != b'\0\0\1\xe0':
            return x
        head, es = y[:9 + y[8]], y[9 + y[8]:]
        parts = es.split(b'\0\0\1')
        for i, n in enumerate(parts[1:], 1):
            if not n:
                continue
            tail = n[len(n.rstrip(b'\0')):] if i < len(parts) - 1 else b''
            n = n[:len(n) - len(tail)]
            if n[0] & 31 == 7:
                self.sps(n)
            if n[0] & 31 in (1, 5):
                try:
                    new = self.slice(n)
                except ValueError:
                    self.skipped += 1
                    return x
                if new is None:
                    return x
                parts[i] = new + tail
        new = b'\0\0\1'.join(parts)
        cut = len(es) - len(new)
        if new == es or cut < 0:
            self.skipped += new != es
            return x
        self.changed += 1
        size = head[4] << 8 | head[5]
        if size:
            head = head[:4] + (size - cut).to_bytes(2, 'big') + head[6:]
        if x[3] & 0x20:
            ad = bytes([x[4] + cut]) + x[5:at] + (b'\xff' * cut if x[4] else b'\0'[:cut] + b'\xff' * (cut - 1))
        else:
            ad = bytes([cut - 1]) + (b'\0' + b'\xff' * (cut - 2) if cut > 1 else b'') if cut else b''
        return x[:3] + bytes([x[3] | (0x20 if cut else 0)]) + ad + head + new

    def packet(self, p):
        if len(p) < 204 or p[0] & 128:
            return p
        return p[:16] + b''.join(self.ts(p[i:i + 188]) if len(p) - i >= 188 and p[i] == 0x47 else p[i:i + 188]
                                 for i in range(16, len(p), 188))
