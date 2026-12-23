"""Small VNC client and server, only for tests. The client decodes everything for real, to detect any desync."""
import queue, random, socket, struct, threading, zlib

RAW, COPY, RRE, TIGHT, ZRLE = 0, 1, 2, 7, 16
LAST_RECT, UNTIL_LAST_RECT = -224, 0xffff
CURSOR, DESKTOP_SIZE, EXT_DESKTOP_SIZE, QEMU_KEY = -239, -223, -308, -258
ALL = (TIGHT, COPY, RRE, RAW, CURSOR, DESKTOP_SIZE, EXT_DESKTOP_SIZE, QEMU_KEY, LAST_RECT)
FORMAT = struct.pack(">BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
RETURN, ESCAPE, UP, DOWN, F1, F2 = 0xff0d, 0xff1b, 0xff52, 0xff54, 0xffbe, 0xffbf


def receive(source, size):
  data = bytearray()
  while len(data) < size:
    part = source.recv(size - len(data))
    if not part: raise EOFError
    data += part
  return bytes(data)


class Client:
  def __init__(self, sock, encodings=ALL, pixelFormat=None):
    self.socket = sock
    self.format = pixelFormat or FORMAT
    self.streams = [zlib.decompressobj() for _ in range(4)]
    self.rects = []
    sock.sendall(b"RFB 003.008\n")
    receive(sock, 12)
    self.security = list(receive(sock, receive(sock, 1)[0]))
    sock.sendall(b"\1")
    assert receive(sock, 4) == b"\0" * 4
    sock.sendall(b"\1")
    self.width, self.height = struct.unpack(">HH", receive(sock, 4))
    receive(sock, 16)
    self.name = receive(sock, *struct.unpack(">I", receive(sock, 4))).decode()
    if pixelFormat: sock.sendall(b"\0\0\0\0" + pixelFormat)
    sock.sendall(struct.pack(">BxH%di" % len(encodings), 2, len(encodings), *encodings))
    self.updates, self.lock = queue.Queue(), threading.Lock()
    threading.Thread(target=self.readAll, daemon=True).start()

  def readAll(self):
    """Like real clients, never stops to read, and asks for more after each update."""
    try:
      while True:
        self.updates.put(self.readUpdate())
        self.request()
    except Exception as e: self.updates.put(e)

  def send(self, message):
    with self.lock: self.socket.sendall(message)

  def request(self, incremental=True):
    self.send(struct.pack(">BBHHHH", 3, incremental, 0, 0, self.width, self.height))

  def key(self, *keys):
    for key in keys:
      for down in (1, 0): self.send(struct.pack(">BBxxI", 4, down, key))

  def type(self, text): self.key(*map(ord, text), RETURN)

  def pointer(self, x, y, buttons=0): self.send(struct.pack(">BBHH", 5, buttons, x, y))

  def data(self):
    size = 0
    for i in range(3):
      byte = receive(self.socket, 1)[0]
      size |= (byte & 0x7f if i < 2 else byte) << 7 * i
      if not byte & 0x80: break
    return receive(self.socket, size)

  def tight(self, width, height):
    pixel = 3 if self.format[:2] == b"\x20\x18" else self.format[0] // 8
    control = receive(self.socket, 1)[0]
    for i in range(4):
      if control >> i & 1: self.streams[i] = zlib.decompressobj()
    control >>= 4
    if control == 8: return receive(self.socket, pixel) * (width * height)
    if control == 9: return self.data()
    assert control < 8, "invalid tight rectangle"
    size = width * height * pixel
    if control & 4:
      kind = receive(self.socket, 1)[0]
      if kind == 1:
        count = receive(self.socket, 1)[0] + 1
        receive(self.socket, count * pixel)
        size = ((width + 7) // 8 if count == 2 else width) * height
    if size < 12: return receive(self.socket, size)
    pixels = self.streams[control & 3].decompress(self.data())
    assert len(pixels) == size, "desynchronized compression"
    return pixels

  def rect(self):
    x, y, width, height, encoding = struct.unpack(">HHHHi", receive(self.socket, 12))
    pixel, content = self.format[0] // 8, None
    if encoding == RAW: content = receive(self.socket, width * height * pixel)
    elif encoding == COPY: receive(self.socket, 4)
    elif encoding == RRE:
      count, = struct.unpack(">I", receive(self.socket, 4))
      content = receive(self.socket, pixel + count * (pixel + 8))
    elif encoding == TIGHT: content = self.tight(width, height)
    elif encoding == ZRLE: receive(self.socket, *struct.unpack(">I", receive(self.socket, 4)))
    elif encoding == CURSOR: receive(self.socket, width * height * pixel + (width + 7) // 8 * height)
    elif encoding == EXT_DESKTOP_SIZE: receive(self.socket, 3 + 16 * receive(self.socket, 1)[0])
    elif encoding not in (DESKTOP_SIZE, QEMU_KEY, LAST_RECT): raise AssertionError("invalid encoding %d" % encoding)
    if encoding in (DESKTOP_SIZE, EXT_DESKTOP_SIZE): self.width, self.height = width, height
    return x, y, width, height, encoding, content

  def readUpdate(self):
    """Reads messages until a screen update. @return its rectangles."""
    while True:
      kind = receive(self.socket, 1)[0]
      if kind == 0: break
      if kind == 3: receive(self.socket, abs(struct.unpack(">3xi", receive(self.socket, 7))[0]))
      else: assert kind == 2, "invalid message %d" % kind
    count, = struct.unpack(">xH", receive(self.socket, 3))
    if count != UNTIL_LAST_RECT: return [self.rect() for _ in range(count)]
    return list(iter(self.rect, (0, 0, 0, 0, LAST_RECT, None)))

  def update(self):
    """@return the rectangles of the next update."""
    update = self.updates.get(timeout=10)
    if isinstance(update, Exception): raise update
    return update

  def waitFor(self, condition):
    while not any(condition(*rect[:5]) for rect in self.update()): pass

  def waitLogin(self):
    """The login screen is the only one to use RRE."""
    self.waitFor(lambda x, y, w, h, encoding: encoding == RRE)


class Session:
  """Plays the VNC server of a session. Updates are random but valid, and Tight streams live as long as the connection."""
  def __init__(self, sock, seed=0, width=640, height=480):
    self.socket, self.random, self.width, self.height = sock, random.Random(seed), width, height
    self.streams = [zlib.compressobj() for _ in range(4)]
    sock.sendall(b"RFB 003.008\n")
    receive(sock, 12)
    sock.sendall(b"\1\1")
    assert receive(sock, 1) == b"\1"
    sock.sendall(b"\0" * 4)
    receive(sock, 1)
    sock.sendall(struct.pack(">HH", width, height) + FORMAT + struct.pack(">I", 4) + b"test")
    assert receive(sock, 1) == b"\0"
    self.format = receive(sock, 19)[3:]
    assert receive(sock, 1) == b"\2"
    count, = struct.unpack(">xH", receive(sock, 3))
    self.encodings = struct.unpack(">%di" % count, receive(sock, 4 * count))
    assert receive(sock, 10)[:2] == b"\3\0" # Full update

  def receiveInput(self, size):
    """Without the update requests, the client can send one at any time."""
    while (data := receive(self.socket, 1)) == b"\3": receive(self.socket, 9)
    return data + receive(self.socket, size - 1)

  MARK = 54321
  def mark(self):
    """Something recognizable, to know when the client has nothing left from before."""
    self.socket.sendall(struct.pack(">BxHHHHHi4x", 0, 1, self.MARK, 0, 1, 1, COPY))

  def tight(self, width, height):
    pixel = 3 if self.format[:2] == b"\x20\x18" else self.format[0] // 8
    size = lambda n: bytes([n]) if n < 128 else bytes([n & 127 | 128, n >> 7]) if n < 16384 else \
                     bytes([n & 127 | 128, n >> 7 & 127 | 128, n >> 14])
    kind = self.random.randrange(5)
    if kind == 0: return b"\x80" + self.random.randbytes(pixel)
    if kind == 1:
      data = self.random.randbytes(self.random.randrange(1, 40000))
      return b"\x90" + size(len(data)) + data
    stream, header, length = self.random.randrange(4), b"", width * height * pixel
    if kind == 2:
      count = self.random.choice((2, 3, 256))
      header = b"\1" + bytes([count - 1]) + self.random.randbytes(count * pixel)
      length = ((width + 7) // 8 if count == 2 else width) * height
    elif kind == 3: header = b"\0"
    data = self.random.randbytes(length)
    if length >= 12:
      data = self.streams[stream].compress(data) + self.streams[stream].flush(zlib.Z_SYNC_FLUSH)
      data = size(len(data)) + data
    return bytes([(stream | (4 if header else 0)) << 4]) + header + data

  def rect(self):
    pixel = self.format[0] // 8
    encoding = self.random.choice([e for e in (TIGHT, TIGHT, TIGHT, RAW, COPY, CURSOR, QEMU_KEY, ZRLE) if e in self.encodings])
    width, height = self.random.randrange(1, 90), self.random.randrange(1, 90)
    header = struct.pack(">HHHHi", 0, 0, width, height, encoding)
    if encoding == TIGHT: return header + self.tight(width, height)
    if encoding == RAW: return header + self.random.randbytes(width * height * pixel)
    if encoding == COPY: return header + b"\0" * 4
    if encoding == CURSOR: return header + self.random.randbytes(width * height * pixel + (width + 7) // 8 * height)
    if encoding == ZRLE: return header + struct.pack(">I", 50) + self.random.randbytes(50)
    return header

  def update(self):
    if self.random.random() < .1: return b"\2"
    if self.random.random() < .1: return struct.pack(">Bxxxi", 3, self.random.choice((5, -5))) + b"hello"
    rects = [self.rect() for _ in range(self.random.randrange(1, 6))]
    if LAST_RECT not in self.encodings or self.random.random() < .5:
      return struct.pack(">BxH", 0, len(rects)) + b"".join(rects)
    # What TigerVNC does, as it doesn't know the number of rectangles in advance
    return struct.pack(">BxH", 0, UNTIL_LAST_RECT) + b"".join(rects) + struct.pack(">HHHHi", 0, 0, 0, 0, LAST_RECT)
