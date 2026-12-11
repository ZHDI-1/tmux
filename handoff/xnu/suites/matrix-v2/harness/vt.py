"""Pinned libvterm reference screen and explicit mode-2026 publication."""
import ctypes as c
from dataclasses import dataclass
import re


class Rect(c.Structure):
    _fields_ = [(name, c.c_int) for name in ("top", "bottom", "left", "right")]


def library():
    lib = c.CDLL("libvterm.so.0")
    for name, result, args in (
        ("new",c.c_void_p,(c.c_int,c.c_int)),("free",None,(c.c_void_p,)),
        ("set_size",None,(c.c_void_p,c.c_int,c.c_int)),
        ("set_utf8",None,(c.c_void_p,c.c_int)),
        ("obtain_screen",c.c_void_p,(c.c_void_p,)),
        ("screen_enable_altscreen",None,(c.c_void_p,c.c_int)),
        ("screen_reset",None,(c.c_void_p,c.c_int)),
        ("screen_get_text",c.c_size_t,(c.c_void_p,c.c_void_p,c.c_size_t,Rect)),
        ("input_write",c.c_size_t,(c.c_void_p,c.c_char_p,c.c_size_t)),
        ("output_read",c.c_size_t,(c.c_void_p,c.c_void_p,c.c_size_t)),
    ):
        fn = getattr(lib,"vterm_"+name)
        fn.argtypes = args
        fn.restype = result
    return lib


@dataclass(frozen=True)
class Publication:
    offset: int
    time_ns: int
    batch_id: int
    timer_event_id: int | None = None


class SyncScan:
    """Recognize DEC mode 2026 boundaries outside VT control strings."""
    def __init__(self):
        self.state = "ground"
        self.body = bytearray()
        self.osc = False

    def boundaries(self, data):
        result = []
        if self.state == "ground" and b"\x1b" not in data:
            return result
        for i, ch in enumerate(data, 1):
            state = self.state
            if state == "string":
                if (self.osc and ch == 7) or ch in (0x18, 0x1a):
                    self.state = "ground"
                elif ch == 0x1b:
                    self.state = "string-esc"
                continue
            if state == "string-esc":
                self.state = "ground" if ch == ord("\\") else "esc"
                if ch == ord("\\"):
                    continue
                state = "esc"
            if ch == 0x1b:
                self.state = "esc"
            elif state == "esc":
                if ch == ord("["):
                    self.state = "csi"
                    self.body.clear()
                elif ch in b"]PX^_":
                    self.state = "string"
                    self.osc = ch == ord("]")
                else:
                    self.state = "ground"
            elif state == "csi":
                if 0x40 <= ch <= 0x7e:
                    if (ch in b"hl" and self.body.startswith(b"?")
                            and b"2026" in self.body[1:].split(b";")):
                        result.append((i, ch == ord("h")))
                    self.state = "ground"
                elif 0x20 <= ch <= 0x3f:
                    if len(self.body) < 256:
                        self.body.append(ch)
                    else:
                        self.state = "ground"
                elif ch in (0x18, 0x1a):
                    self.state = "ground"
        return result


class ReferenceVT:
    """Expose stable read boundaries and explicit synchronized releases.

    The timeout policy belongs to the reference endpoint and is frozen per run.
    Input is raw bytes in strict order. Batch timestamps come from the reader.
    """
    def __init__(self, cols, rows, timeout_ns=1_000_000_000):
        self.lib = library()
        self.term = self.lib.vterm_new(rows, cols)
        self.cols, self.rows = cols, rows
        self.lib.vterm_set_utf8(self.term, 1)
        self.screen = self.lib.vterm_obtain_screen(self.term)
        self.lib.vterm_screen_enable_altscreen(self.screen, 1)
        self.lib.vterm_screen_reset(self.screen, 1)
        self.scan = SyncScan()
        self.offset = 0
        self.last_batch = -1
        self.timer = None
        self.timer_id = 0
        self.timeout_ns = timeout_ns
        self.sync = False
        self.buffer = c.create_string_buffer(max(4096, 6*cols*rows))

    def text(self, top=0, bottom=None, left=0, right=None):
        rect = Rect(top, self.rows if bottom is None else bottom,
                    left, self.cols if right is None else right)
        n = self.lib.vterm_screen_get_text(self.screen, self.buffer, len(self.buffer), rect)
        return self.buffer.raw[:n]

    def feed(self, data):
        if data and self.lib.vterm_input_write(self.term, data, len(data)) != len(data):
            raise RuntimeError("reference VT did not consume the complete byte slice")
        self.offset += len(data)

    def advance(self, now, publish):
        if self.sync and self.timer is not None and now >= self.timer:
            self.timer_id += 1
            publish(Publication(self.offset, self.timer, self.last_batch, self.timer_id))
            self.sync = False
            self.timer = None

    def ingest(self, data, batch_id, read_ns, publish):
        self.advance(read_ns, publish)
        self.last_batch = batch_id
        start = 0
        positions = self.scan.boundaries(data)
        for end, enabled in positions:
            self.feed(data[start:end])
            start = end
            if enabled:
                if not self.sync and self.timeout_ns:
                    self.timer = read_ns + self.timeout_ns
                self.sync = True
            elif self.sync:
                self.sync = False
                self.timer = None
                publish(Publication(self.offset, read_ns, batch_id))
        self.feed(data[start:])
        if not self.sync and (start != len(data) or not positions):
            publish(Publication(self.offset, read_ns, batch_id))

    def answer(self):
        buf = c.create_string_buffer(4096)
        n = self.lib.vterm_output_read(self.term, buf, len(buf))
        return buf.raw[:n]

    def resize(self, cols, rows):
        self.cols, self.rows = cols, rows
        self.lib.vterm_set_size(self.term, rows, cols)
        self.buffer = c.create_string_buffer(max(4096,6*cols*rows))

    def close(self):
        self.lib.vterm_free(self.term)


def columns(text):
    """Display width for ASCII probes with UTF-8 chrome before the probe."""
    import unicodedata
    return sum(0 if unicodedata.combining(ch) or ch in "\ufe0f\u200d" else
               2 if unicodedata.east_asian_width(ch) in "FW" else 1 for ch in text)


def acks_in_region(vt, region, token):
    top,left=region
    if top+34>vt.rows or left+38>vt.cols:
        return
    lead=b"ACK-"+token+b"-"
    viewport=vt.text(top+2,top+34,left,left+38)
    for index,row in enumerate(viewport.split(b"\n")):
        if not row.startswith(lead):
            continue
        try:
            number,key=row[len(lead):len(lead)+10].split(b"-")
            sequence=int(number,16)
            if len(number)==7 and len(key)==2 and sequence%32==index:
                yield sequence,int(key,16)
        except ValueError:
            continue

