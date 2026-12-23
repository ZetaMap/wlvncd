"""Tests of the frontend, the part that talks to the network. Here, Python is the client, the manager and wayvnc."""
import os, random, signal, socket, struct, subprocess, sys, threading, time, unittest
from rfb import *

BINARY = os.path.abspath(sys.argv.pop(1))
USER, READY, ASK, SAY, FAILED, SESSION, LOGIN, ANSWER, CANCEL, RESUME, LEAVE = range(11)
FUZZ = int(os.environ.get("FUZZ", 200))
MESSAGE = struct.Struct("@ii128s1024s32s32s??2x") # struct message
SETTINGS = {"GEOM": "1280x720", "LOGIN_TIMEOUT": "2m",
            "LAYOUTS": "us fr", "LANGS": "en_US fr_FR", "THEMES": "dark light", "LANG": "C.UTF-8",
            "ASAN_OPTIONS": "detect_leaks=0", "PATH": os.environ["PATH"], "HOME": "/tmp"}


class Frontend:
  def __init__(self, users=("alice", "bob"), encodings=ALL, pixelFormat=None, handshake=True, **settings):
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
    if handshake: self.client = Client(network, encodings, pixelFormat)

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

  def playUntilLogin(self, session, data):
    """Sends this and ends the session, while the client reads everything until the login screen is back."""
    session.mark()
    self.client.waitFor(lambda x, *_: x == session.MARK)
    session.socket.sendall(data)
    session.socket.close()
    self.expect(LEAVE) # Too short to be resumed
    self.send(READY)
    self.client.waitLogin()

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
    def stop():
      code, errors = frontend.stop()
      self.assertNotIn("Sanitizer", errors)
      self.assertNotIn("runtime error", errors)
    self.addCleanup(stop)
    return frontend

  # region login

  def testLogin(self):
    f = self.start()
    f.client.request(False)
    self.assertEqual([r[4] for r in f.client.update()], [RRE, RAW])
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
    f.client.request(False)
    f.client.update()
    f.client.key(RETURN)
    f.expect(LOGIN)
    f.client.request()
    f.client.update()
    f.client.request()
    time.sleep(.1)
    f.send(SAY, text="Approve on your phone")
    self.assertTrue(f.client.update())

  def testPixelFormats(self):
    for name, values in {"rgb565": (16, 16, 1, 1, 31, 63, 31, 11, 5, 0), "rgb332": (8, 8, 0, 1, 7, 7, 3, 0, 3, 6)}.items():
      with self.subTest(name):
        f = self.start(encodings=(RAW,), pixelFormat=struct.pack(">BBBBHHHBBB3x", *values))
        f.client.request(False)
        self.assertEqual([r[4] for r in f.client.update()], [RAW, RAW])

  # endregion
  # region session

  def testSameConnection(self):
    """Many sessions one after the other. The client would fail to decompress if one stream wasn't reset."""
    f = self.start()
    for i in range(6):
      session = f.openSession(seed=i, width=640 + i * 50)
      self.assertNotIn(RRE, session.encodings)
      f.playUntilLogin(session, b"".join(session.update() for _ in range(30)))
      self.assertEqual(f.client.width, 640 + i * 50)

  def testTruncated(self):
    """The session can die at any time, but the client must never see half of something."""
    chooser = random.Random(42)
    f = self.start()
    for i in range(1000):
      session = f.openSession(seed=i)
      data = b"".join(session.update() for _ in range(3))
      f.playUntilLogin(session, data[:chooser.randrange(len(data))])

  def testResume(self):
    f = self.start()
    session = f.openSession()
    time.sleep(3.1)
    session.socket.close()
    f.expect(RESUME)
    f.client.key(RETURN) # Lost, but must not be taken by the login screen
    time.sleep(.1)
    session = f.giveSession(seed=1)
    f.client.key(ord("a"))
    self.assertEqual(session.receiveInput(8), struct.pack(">BBxxI", 4, 1, ord("a")))

    time.sleep(3.1)
    session.socket.close()
    f.expect(RESUME)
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
          session.socket.sendall(session.update())
          time.sleep(.01)
      except OSError: pass
    threading.Thread(target=play).start()
    f.expect(LEAVE)
    self.assertTrue(3 <= time.time() - start < 5)
    f.send(READY)
    f.client.waitLogin()
    # And with new streams
    f.playUntilLogin(f.openSession(seed=1), b"")

  def testClosedByManager(self):
    """After a logout or too many tries. A reset instead of the end would be displayed as an error."""
    f = self.start()
    session = f.openSession()
    session.socket.close()
    f.expect(LEAVE)
    f.manager.shutdown(socket.SHUT_RDWR)
    self.expectClosed(f)

  def expectClosed(self, f):
    with self.assertRaises(EOFError):
      while True: f.client.update()
    f.network.shutdown(socket.SHUT_RDWR)
    self.assertEqual(f.process.wait(3), 0)

  def testLoginTimeout(self):
    for value, isKilled in ("1s", True), ("off", False), ("5", False), ("1mn", False):
      with self.subTest(value=value):
        f = Frontend(LOGIN_TIMEOUT=value)
        try: code = f.process.wait(1.5)
        except subprocess.TimeoutExpired: code = None
        self.assertEqual(code, -signal.SIGALRM if isKilled else None)
        self.assertEqual("Invalid duration" in f.stop()[1], value in ("5", "1mn"))

  def testInputDuringSession(self):
    f = self.start()
    session = f.openSession()
    messages = [struct.pack(">BBHH", 5, 1, 10, 20), struct.pack(">BxxxI", 6, 4) + b"text", struct.pack(">BxxxI", 6, 9000) + b"x" * 9000,
                struct.pack(">BBHII", 255, 0, 1, 97, 30), struct.pack(">BxHHBx", 251, 800, 600, 1) + b"\0" * 16]
    for message in messages: f.client.send(message)
    for message in messages: self.assertEqual(session.receiveInput(len(message)), message)

  def testLargeClipboard(self):
    """Before the login, so it must not take memory."""
    f = self.start()
    f.client.request(False)
    f.client.waitLogin()
    f.client.send(struct.pack(">Bxxxi", 6, 200 << 20) + b"x" * (200 << 20))
    f.openSession()
    with open("/proc/%d/status" % f.process.pid) as status:
      peak = next(int(line.split()[1]) for line in status if line.startswith("VmHWM"))
    self.assertLess(peak, 150 << 10) # In KB, mostly because of the sanitizers

  def testZrleOnly(self):
    """Its compression cannot be reset, so the connection must be closed properly instead of being corrupted."""
    f = self.start(encodings=(ZRLE, RRE, RAW, DESKTOP_SIZE))
    session = f.openSession()
    self.assertIn(ZRLE, session.encodings)
    session.socket.sendall(session.update())
    session.socket.close()
    self.expectClosed(f)

  # endregion
  # region security

  def testFuzz(self):
    """Everything here can be sent by anyone, before any login."""
    chooser = random.Random(7)
    number = lambda *values: chooser.choice(values + (chooser.randrange(65536),))
    def message():
      kind = chooser.choice((0, 2, 3, 3, 4, 4, 4, 4, 5, 5, 6, 251, 255, chooser.randrange(256)))
      if kind == 0: return b"\0\0\0\0" + bytes([chooser.choice((8, 16, 32, 32, 24)), 24, chooser.randrange(3), 1]) + chooser.randbytes(12)
      if kind == 2:
        count = chooser.choice((0, 1, 20, 256, 300))
        return struct.pack(">BxH", 2, count) + b"".join(struct.pack(">i", chooser.choice(ALL + (ZRLE, chooser.randrange(-2**31, 2**31)))) for _ in range(count))
      if kind == 3: return b"\3" + chooser.randbytes(9)
      if kind == 4: return struct.pack(">BBxxI", 4, 1, chooser.choice((RETURN, ESCAPE, UP, DOWN, F1, F2, 0xff08, 0xffc0, 97, 0xe9, 0x1000000 | chooser.randrange(0x110000), chooser.randrange(2**32))))
      if kind == 5: return struct.pack(">BBHH", 5, chooser.choice((0, 1, 8, 16, 255)), number(500, 640, 800), number(300, 360, 500))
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
    """The session belongs to the user, who can replace wayvnc by anything."""
    chooser = random.Random(3)
    for i in range(FUZZ):
      with self.subTest(seed=i):
        f = Frontend(handshake=False)
        f.network.sendall(b"RFB 003.008\n\1\1" + struct.pack(">BxH%di" % len(ALL), 2, len(ALL), *ALL) +
                          struct.pack(">BBHHHH", 3, 0, 0, 0, 800, 600) + struct.pack(">BBxxI", 4, 1, RETURN))
        threading.Thread(target=self.discard, args=(f.network,), daemon=True).start()
        f.expect(LOGIN)
        session = f.giveSession(seed=i)
        data = bytearray(b"".join(session.update() for _ in range(8)))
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
