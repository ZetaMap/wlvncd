"""Tests of the frontend, the part that talks to the network. Python plays the client, the manager and the session."""
import os, random, signal, socket, struct, subprocess, sys, threading, time, unittest, zlib

BINARY = os.path.abspath(sys.argv.pop(1))
USER, READY, ASK, SAY, FAILED, SESSION, LOGIN, ANSWER, CANCEL, RESUME, LEAVE = range(11)
MESSAGE = struct.Struct("@ii128s1024s32s32s??2x") # struct message
FUZZ = int(os.environ.get("FUZZ", 200))
SETTINGS = {"GEOM": "1280x720", "LOGIN_TIMEOUT": "2m",
            "LAYOUTS": "us fr", "LANGS": "en_US fr_FR", "THEMES": "dark light", "LANG": "C.UTF-8",
            "ASAN_OPTIONS": "detect_leaks=0", "PATH": os.environ["PATH"], "HOME": "/tmp"}

RETURN, ESCAPE, UP, DOWN, F1, F2, SHIFT = 0xff0d, 0xff1b, 0xff52, 0xff54, 0xffbe, 0xffbf, 0xffe1
RAW, DESKTOP_SIZE, KEY_CODES, CLIPBOARD = 0, -223, -258, -1063131698
FORMAT = struct.pack(">BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
BACKGROUND = bytes.fromhex("1c1410") # Of the login screen, as BGR


def receive(source, size):
  data = bytearray()
  while len(data) < size:
    part = source.recv(size - len(data))
    if not part: raise EOFError
    data += part
  return bytes(data)

def setEncodings(*encodings): return struct.pack(">BxH%di" % len(encodings), 2, len(encodings), *encodings)


class Client:
  """Draws in `image`, and always asks for more. Protocols are up to the library, so the simplest one is enough."""
  def __init__(self, sock):
    self.socket, self.lock, self.changed = sock, threading.Lock(), threading.Condition()
    self.error = self.clipboard = None
    self.hasKeyCodes = False # Not before LibVNCServer 0.9.14
    receive(sock, 12)
    sock.sendall(b"RFB 003.008\n")
    assert 1 in receive(sock, receive(sock, 1)[0])
    sock.sendall(b"\1")
    assert receive(sock, 4) == b"\0" * 4
    sock.sendall(b"\1")
    self.width, self.height = struct.unpack(">HH", receive(sock, 4))
    receive(sock, struct.unpack(">16xI", receive(sock, 20))[0])
    self.image = bytearray(self.width * self.height * 4)
    self.send(b"\0" * 4 + FORMAT + setEncodings(RAW, DESKTOP_SIZE, KEY_CODES))
    self.request(False)
    threading.Thread(target=self.readAll, daemon=True).start()

  def readAll(self):
    try:
      while True:
        kind = receive(self.socket, 1)[0]
        if kind == 0:
          for _ in range(*struct.unpack(">xH", receive(self.socket, 3))): self.readRect()
          self.request()
        elif kind == 3:
          size, = struct.unpack(">3xi", receive(self.socket, 7))
          self.clipboard = receive(self.socket, abs(size))
          if size < 0 and self.clipboard[0] == 0x10: self.clipboard = zlib.decompress(self.clipboard[4:])[4:]
        else: assert kind == 2, "invalid message %d" % kind
        with self.changed: self.changed.notify_all()
    except (EOFError, OSError, AssertionError) as e:
      with self.changed:
        self.error = e
        self.changed.notify_all()

  def readRect(self):
    x, y, width, height, encoding = struct.unpack(">HHHHi", receive(self.socket, 12))
    self.hasKeyCodes |= encoding == KEY_CODES
    if encoding == DESKTOP_SIZE: self.width, self.height, self.image = width, height, bytearray(width * height * 4)
    else: assert encoding in (RAW, KEY_CODES), "invalid encoding %d" % encoding
    if encoding != RAW: return
    pixels = receive(self.socket, width * height * 4)
    for row in range(height):
      start = ((y + row) * self.width + x) * 4
      self.image[start:start + width * 4] = pixels[row * width * 4:(row + 1) * width * 4]

  def waitFor(self, condition):
    with self.changed:
      if not self.changed.wait_for(lambda: self.error or condition(), 10): raise TimeoutError
      if self.error and not condition(): raise self.error

  def waitColor(self, color): self.waitFor(lambda: self.image[:3] == color)
  def waitLogin(self): self.waitColor(BACKGROUND)

  def send(self, message):
    with self.lock: self.socket.sendall(message)

  def request(self, incremental=True): self.send(struct.pack(">BBHHHH", 3, incremental, 0, 0, self.width, self.height))

  def key(self, *keys):
    for key in keys: self.send(b"".join(struct.pack(">BBxxI", 4, down, key) for down in (1, 0)))

  def type(self, text): self.key(*(ord(c) if ord(c) < 256 else 0x1000000 | ord(c) for c in text), RETURN)


class Session:
  """Plays the VNC server of a session."""
  def __init__(self, sock, width=640, height=480):
    self.socket, self.width, self.height = sock, width, height
    sock.sendall(b"RFB 003.008\n")
    receive(sock, 12)
    sock.sendall(b"\1\1")
    receive(sock, 1)
    sock.sendall(b"\0" * 4)
    receive(sock, 1)
    sock.sendall(struct.pack(">HH", width, height) + FORMAT + struct.pack(">I", 4) + b"test")

  def image(self, color):
    header = struct.pack(">BxHHHHHi", 0, 1, 0, 0, self.width, self.height, RAW)
    return header + (color + b"\0") * self.width * self.height

  def input(self):
    """@return the next message that is neither a setting nor an update request."""
    while True:
      kind = receive(self.socket, 1)
      if kind == b"\0": receive(self.socket, 19)
      elif kind == b"\2": receive(self.socket, 4 * struct.unpack(">xH", receive(self.socket, 3))[0])
      elif kind == b"\3": receive(self.socket, 9)
      elif kind == b"\6":
        header = receive(self.socket, 7)
        return kind + header + receive(self.socket, *struct.unpack(">3xI", header))
      else:
        message = kind + receive(self.socket, {4: 7, 5: 5, 255: 11}[kind[0]])
        if message[-4:] != struct.pack(">I", SHIFT): return message # Sent at the start, for GNOME


class Frontend:
  def __init__(self, users=("alice", "bob"), handshake=True, **settings):
    stdin, network = socket.socketpair()
    channel, self.manager = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    self.manager.settimeout(10)
    network.settimeout(10)
    read, write = os.pipe()
    self.process = subprocess.Popen(["/bin/sh", "-c", 'exec "$0" 3<&%d' % channel.fileno(), BINARY], stdin=stdin,
                                    stderr=write, pass_fds=[channel.fileno()], env=SETTINGS | settings)
    os.close(write)
    stdin.close()
    channel.close()
    self.errors, self.network = os.fdopen(read), network
    for i, name in enumerate(users): self.send(USER, name, name.capitalize(), value=1000 + i)
    self.send(READY)
    if handshake: self.client = Client(network)

  def send(self, kind, name="", text="", value=0, layout="", language="", fd=None):
    data = MESSAGE.pack(kind, value, *(s.encode() for s in (name, text, layout, language)), False, False)
    if fd is None: self.manager.sendall(data)
    else: socket.send_fds(self.manager, [data], [fd])

  def expect(self, kind):
    fields = MESSAGE.unpack(self.manager.recv(MESSAGE.size))
    assert fields[0] == kind, "message %d instead of %d" % (fields[0], kind)
    return [f.split(b"\0")[0].decode() if isinstance(f, bytes) else f for f in fields[2:]]

  def openSession(self, **arguments):
    """Logs in, without testing the login itself."""
    self.client.key(RETURN)
    self.expect(LOGIN)
    return self.giveSession(**arguments)

  def giveSession(self, idle=-1, **arguments):
    ours, theirs = socket.socketpair()
    ours.settimeout(10)
    self.send(SESSION, value=idle, fd=theirs.fileno())
    theirs.close()
    return Session(ours, **arguments)

  def giveClosedSession(self):
    ours, theirs = socket.socketpair()
    ours.close()
    self.send(SESSION, fd=theirs.fileno())
    theirs.close()

  def stop(self):
    for s in self.network, self.manager:
      try: s.shutdown(socket.SHUT_RDWR) # Not only close(), a thread can still use it
      except OSError: pass
      s.close()
    code = self.process.wait(10)
    with self.errors: return code, self.errors.read()


class FrontendTest(unittest.TestCase):
  def start(self, *arguments, **settings):
    frontend = Frontend(*arguments, **settings)
    self.addCleanup(self.stopClean, frontend)
    return frontend

  # region login

  def testLogin(self):
    f = self.start()
    f.client.waitLogin()
    f.client.key(DOWN, RETURN)
    self.assertEqual(f.expect(LOGIN)[0], "bob")
    f.send(ASK, "bob", "Password: ")
    f.client.type("s3crét")
    self.assertEqual(f.expect(ANSWER)[1], "s3crét")
    f.send(FAILED, text="Authentication failure")
    self.assertEqual(f.expect(LOGIN)[0], "bob") # Not asked again

  def testTypedUser(self):
    f = self.start(())
    self.assertEqual(f.expect(LOGIN)[0], "")
    f.send(ASK, "", "login:", 1)
    f.client.type("carol")
    self.assertEqual(f.expect(ANSWER)[1], "carol")
    f.send(FAILED)
    self.assertEqual(f.expect(LOGIN)[0], "")

  def testTypedInList(self):
    """Typing a name must always work, even if it's the beginning of another one."""
    f = self.start(("bob", "bobby", "carol"))
    f.client.type("bobb")
    self.assertEqual(f.expect(LOGIN)[0], "bobby")
    f.send(ASK, "bobby", "Password: ")
    f.client.key(ESCAPE)
    f.expect(CANCEL)
    f.client.key(0xffe1, 0xff54) # Shift alone does nothing, then down
    f.client.type("bobine")
    self.assertEqual(f.expect(LOGIN)[0], "")
    f.send(ASK, "", "login:", 1)
    self.assertEqual(f.expect(ANSWER)[1], "bobine")

  def testCancel(self):
    f = self.start()
    f.client.key(RETURN)
    f.expect(LOGIN)
    f.send(ASK, "alice", "Password: ")
    f.client.key(ord("x"), ESCAPE)
    f.expect(CANCEL)
    f.client.key(DOWN, RETURN)
    self.assertEqual(f.expect(LOGIN)[0], "bob")
    f.send(ASK, "bob", "Password: ")
    f.client.type("y")
    self.assertEqual(f.expect(ANSWER)[1], "y") # Nothing remains from the previous one

  def testTypedBeforeAsked(self):
    f = self.start()
    f.client.key(RETURN)
    f.expect(LOGIN)
    f.client.type("password")
    f.client.type("123456")
    time.sleep(.2) # A slow PAM module
    f.send(ASK, "alice", "Password: ")
    self.assertEqual(f.expect(ANSWER)[1], "password")
    f.send(ASK, "alice", "Code: ", 1)
    self.assertEqual(f.expect(ANSWER)[1], "123456")

  def testOptions(self):
    f = self.start()
    f.client.key(F1, RETURN)
    layout, language, layoutTouched, languageTouched = f.expect(LOGIN)[2:6]
    self.assertEqual((layout, language, layoutTouched, languageTouched), ("fr", "en_US", True, False))
    f.send(ASK, "alice", "Password: ")
    f.client.key(F2) # PAM must be restarted to translate it
    f.expect(CANCEL)
    message = f.expect(LOGIN)
    self.assertEqual((message[0], message[3]), ("alice", "fr_FR"))

  def testMessageDuringWait(self):
    """PAM can block right after a message, like for a phone confirmation, so it must be displayed at once."""
    f = self.start()
    f.client.waitLogin()
    f.client.key(RETURN)
    f.expect(LOGIN)
    time.sleep(.3)
    before = bytes(f.client.image)
    f.send(SAY, text="Approve on your phone")
    f.client.waitFor(lambda: f.client.image != before)

  # endregion
  # region session

  def testSameConnection(self):
    f = self.start()
    for i in range(20):
      session, color = f.openSession(width=640 + 8 * i), bytes((i, 200, 100))
      session.socket.sendall(session.image(color))
      f.client.waitColor(color)
      self.assertEqual(f.client.width, session.width)
      session.socket.sendall(session.image(color)[:i * 1000]) # It can die at any time
      session.socket.close()
      f.expect(LEAVE) # Too short to be resumed
      f.send(READY)
      f.client.waitLogin()

  def testResume(self):
    f = self.start()
    session = f.openSession()
    time.sleep(2.1)
    session.socket.close()
    f.expect(RESUME)
    f.client.key(RETURN) # Lost, but must not be taken by the login screen
    time.sleep(.1)
    f.giveClosedSession()
    f.expect(RESUME)
    session = f.giveSession()
    f.client.key(ord("a"))
    self.assertEqual(session.input(), struct.pack(">BBxxI", 4, 1, ord("a")))

    time.sleep(2.1)
    session.socket.close()
    f.expect(RESUME)
    time.sleep(1)
    f.giveClosedSession()
    f.expect(LEAVE)
    f.send(READY)
    f.client.waitLogin()

  def testIdle(self):
    """Only the user counts, not what the session displays nor what the client does by itself."""
    f = self.start()
    session, start = f.openSession(idle=2), time.time()
    time.sleep(1.2)
    f.client.key(ord("a"))
    def play():
      try:
        while True:
          session.socket.sendall(session.image(os.urandom(3)))
          time.sleep(.01)
      except OSError: pass
    threading.Thread(target=play).start()
    f.expect(LEAVE)
    self.assertTrue(3 <= time.time() - start < 5)
    f.send(READY)
    f.client.waitLogin()

  def testInput(self):
    f = self.start()
    session = f.openSession()
    # Announces the support of physical keys
    session.socket.sendall(struct.pack(">BxHHHHHi", 0, 1, 0, 0, 0, 0, KEY_CODES) + session.image(b"abc"))
    f.client.waitColor(b"abc")
    messages = [struct.pack(">BBHH", 5, 1, 10, 20), struct.pack(">BxxxI", 6, 4) + b"text",
                struct.pack(">BBxxI", 4, 0, 0xe9)]
    if f.client.hasKeyCodes: messages.append(struct.pack(">BBHII", 255, 0, 1, 97, 30))
    for message in messages:
      f.client.send(message)
      self.assertEqual(session.input(), message)
    f.client.send(struct.pack(">BxxxI", 6, 2) + "é!".encode("latin1"))
    self.assertEqual(session.input()[8:], b"\xe9!")
    for text in "é!".encode("latin1"), "é!".encode(): # Both exist
      session.socket.sendall(struct.pack(">BxxxI", 3, len(text)) + text)
      f.client.waitFor(lambda: f.client.clipboard == b"\xe9!")
      f.client.clipboard = None

    if not f.client.hasKeyCodes: return
    # With a newer extension, made for UTF-8
    f.client.send(setEncodings(RAW, CLIPBOARD))
    f.client.waitFor(lambda: f.client.clipboard)
    text, compressor = "5 €\r\né\0".encode(), zlib.compressobj()
    text = compressor.compress(struct.pack(">I", len(text)) + text) + compressor.flush(zlib.Z_SYNC_FLUSH)
    f.client.send(struct.pack(">Bxxxii", 6, -len(text) - 4, 0x10000001) + text)
    self.assertEqual(session.input()[8:], b"5 ?\n\xe9")
    session.socket.sendall(struct.pack(">BxxxI", 3, 5) + "5€!".encode())
    f.client.waitFor(lambda: f.client.clipboard == "5€!\0".encode())

  def testClosedByManager(self):
    """After a logout with LOGOUT=close, or too many tries."""
    f = self.start()
    f.openSession().socket.close()
    f.expect(LEAVE)
    f.manager.shutdown(socket.SHUT_RDWR)
    self.assertEqual(f.process.wait(3), 0)

  def testLoginTimeout(self):
    for value, isKilled in ("1s", True), ("off", False), ("5", False), ("1mn", False):
      with self.subTest(value=value):
        f = Frontend(LOGIN_TIMEOUT=value)
        try: code = f.process.wait(1.5)
        except subprocess.TimeoutExpired: code = None
        self.assertEqual(code, -signal.SIGALRM if isKilled else None)
        self.assertEqual("Invalid duration" in f.stop()[1], value in ("5", "1mn"))

  # endregion
  # region security

  def testLargeClipboard(self):
    """Before the login, so it must not take memory."""
    f = self.start()
    f.client.waitLogin()
    try: f.client.send(struct.pack(">Bxxxi", 6, 200 << 20) + b"x" * (200 << 20))
    except OSError: return # Closed, also good
    f.openSession()
    with open("/proc/%d/status" % f.process.pid) as status:
      peak = next(int(line.split()[1]) for line in status if line.startswith("VmHWM"))
    self.assertLess(peak, 150 << 10) # In KB, mostly because of the sanitizers

  def testFuzz(self):
    """Everything here can be sent by anyone, before any login."""
    chooser = random.Random(7)
    number = lambda *values: chooser.choice(values + (chooser.randrange(65536),))
    def message():
      kind = chooser.choice((0, 2, 3, 3, 4, 4, 4, 4, 5, 5, 6, 251, 255, chooser.randrange(256)))
      if kind == 0:
        size, version = chooser.choice((8, 16, 32, 32, 24)), chooser.randrange(3)
        return bytes([0, 0, 0, 0, size, 24, version, 1]) + chooser.randbytes(12)
      if kind == 2:
        count = chooser.choice((0, 1, 20, 256, 300))
        known = (*range(17), *range(-320, -200), CLIPBOARD)
        return setEncodings(*(chooser.choice((*known, chooser.randrange(-2**31, 2**31))) for _ in range(count)))
      if kind == 3: return b"\3" + chooser.randbytes(9)
      if kind == 4:
        keys = (RETURN, ESCAPE, UP, DOWN, F1, F2, 0xff08, 0xffc0, 97, 0xe9, 0x1000000 | chooser.randrange(0x110000))
        return struct.pack(">BBxxI", 4, 1, chooser.choice((*keys, chooser.randrange(2**32))))
      if kind == 5:
        buttons = chooser.choice((0, 1, 8, 16, 255))
        return struct.pack(">BBHH", 5, buttons, number(500, 640, 800), number(300, 360, 500))
      if kind == 6:
        size = chooser.choice((0, 5, 70000, -5))
        return struct.pack(">Bxxxi", 6, size) + b"x" * abs(size)
      return bytes([kind]) + chooser.randbytes(11)

    for i in range(FUZZ):
      with self.subTest(seed=i):
        f = Frontend(users=chooser.choice(((), ("alice", "bob", "carol", "dave", "eve", "frank"))), handshake=False)
        threading.Thread(target=self.answerRandomly, args=(f, random.Random(i)), daemon=True).start()
        threading.Thread(target=self.discard, args=(f.network,), daemon=True).start()
        try:
          f.network.sendall(b"RFB 003.008\n\1\1")
          for _ in range(chooser.randrange(5, 100)): f.network.sendall(message())
        except OSError: pass
        self.stopClean(f)

  def testFuzzSession(self):
    """The session belongs to the user, who can replace the VNC server by anything."""
    chooser = random.Random(3)
    for i in range(FUZZ):
      with self.subTest(seed=i):
        f = Frontend(handshake=False)
        f.network.sendall(b"RFB 003.008\n\1\1" + struct.pack(">BBHHHH", 3, 0, 0, 0, 800, 600) +
                          struct.pack(">BBxxI", 4, 1, RETURN))
        threading.Thread(target=self.discard, args=(f.network,), daemon=True).start()
        f.expect(LOGIN)
        session = f.giveSession(width=16, height=16)
        data = bytearray(session.image(b"abc") + b"\2" + struct.pack(">BxxxI", 3, 5) + b"hello" + session.image(b"def"))
        for _ in range(chooser.randrange(1, 9)):
          position = chooser.choice((chooser.randrange(16), chooser.randrange(len(data))))
          data[position] = chooser.choice((0, 1, 7, 0x7f, 0x80, 0xff, chooser.randrange(256)))
        try:
          session.socket.sendall(data)
          session.socket.shutdown(socket.SHUT_WR)
          while session.socket.recv(1 << 16): pass # Until the end is noticed
        except OSError: pass
        self.stopClean(f)

  def stopClean(self, f):
    code, errors = f.stop()
    self.assertNotIn("Sanitizer", errors)
    self.assertNotIn("runtime error", errors)
    self.assertIn(code, (0, 1, -signal.SIGPIPE)) # Killed by a write if we left first

  @staticmethod
  def discard(network):
    try:
      while network.recv(1 << 20): pass
    except OSError: pass

  @staticmethod
  def answerRandomly(f, chooser):
    try:
      while f.manager.recv(MESSAGE.size):
        time.sleep(.002) # Like PAM, else a refused empty login loops
        f.send(chooser.choice((ASK, ASK, SAY, FAILED)), "é" * 50, "x" * chooser.randrange(1000), 1)
    except (OSError, ValueError): pass

  # endregion

unittest.main(verbosity=2)
