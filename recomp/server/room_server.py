#!/usr/bin/env python3
"""room_server.py - the online room server for the Star Fox Assault recompilation.

Players' games connect here (TCP, port 47821 by default) to find each other: they list public rooms,
create a room (public, or private with a code to share), join one by code, or use Quick Match. When the
room's host starts the match, every player's game restarts (the copies must start from the same state to stay
in step) and connects again with the ticket it was given; once all are back the server passes the game's own netplay messages between the room's players
(lockstep: only controller input, a RAM hash once a second, and before the start the host's settings and
memory card saves), so nobody has to open a port or know an address.

Python 3.8+, standard library only. Run:  python3 room_server.py [--port 47821] [--host 0.0.0.0]

Messages, both ways: type (1 byte), length of the rest (4 bytes, big-endian), the rest. Lobby messages carry
text: "key=value" lines; a room list has one "room ..." line per room with space-separated key=value pairs.
Game messages (types 1-5) are passed on unchanged.
"""
import argparse
import asyncio
import json
import logging
import random
import secrets
import struct
import time
import urllib.error
import urllib.request

# game messages (netplay.c), passed between a started room's players
GAME_TYPES = {1, 2, 3, 4, 5, 7, 8, 10}  # 7: MSG_STATS, 8: MSG_LAG, 10: MSG_TPING
MSG_INPUT = 1
MSG_FRAME = 9   # (to the games, timed matches) one frame's inputs for every player: see Timed
MSG_TPING = 10  # (timed matches) sent back by the game as it is: the round trip
MSG_SETTINGS, MSG_FILE, MSG_START = 3, 4, 5
MSG_GONE = 6  # (to the games) the player in slot [0] left the match ([1]: taken out, a CAUSE_)
MSG_STATS = 7  # (from a game) how it's running, a line for the log
MSG_LAG = 8    # (from a game) ms it waited on each slot in the last second, 4 x uint16; (to a game) [1, cause]: you're
               # taken out, or [2, cause, slot, name...]: the match is waiting on that player
CAUSE_PING, CAUSE_SPEED = 1, 2  # a slow connection, or a computer that can't keep up
MAX_DELAY = 8  # input delay cap (frames): one slow connection mustn't make everyone's controls heavy
# a player whose late inputs keep the others waiting this long (ms, in the last LAG_WINDOW_S) is taken out
LAG_LIMIT_MS = 3000
LAG_WINDOW_S = 10
LAG_GRACE_S = 15   # not in the match's first seconds (the games load the stage, everyone may wait)
SLOW_PING_MS = 250
LAG_WARN_S = 30    # private rooms only warn (friends decide for themselves): at most this often
MATCH_SPLIT_MS = 250  # Quick Match keeps players under this apart from those over it


def live_rtt_ms(c):
    """a connection's round trip as the operating system measures it (Linux; 0 elsewhere): the games in a match
    aren't pinged, and a connection can get worse after the room's pings were taken"""
    try:
        import socket
        sock = c.writer.get_extra_info("socket")
        info = sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 104)
        return struct.unpack_from("I", info, 68)[0] // 1000  # tcpi_rtt, microseconds
    except Exception:
        return 0
# lobby
L_HELLO, L_LIST, L_ROOMS, L_CREATE, L_JOIN, L_QUICK = 16, 17, 18, 19, 20, 21
L_STATE, L_START, L_KICK, L_LEAVE, L_ERROR, L_KICKED = 22, 23, 24, 25, 26, 27
L_STARTED, L_PING, L_PONG, L_WELCOME, L_LAUNCH = 28, 29, 30, 31, 32

MAX_LOBBY_MSG = 4096
MAX_GAME_MSG = 4 << 20         # memory card saves are sent before the start; a .gci is at most ~0.5 MB
MAX_SETUP_BYTES = 16 << 20     # all the host's setup messages together
MAX_CLIENTS = 400
MAX_PER_IP = 8
MAX_ROOMS = 150
LOBBY_IDLE_S = 15 * 60         # a connection that never starts a match is dropped after this
GAME_IDLE_S = 60               # in a match, no message from a player for this long ends it
LAUNCH_WAIT_S = 90             # a started room waits this long for every player's game to restart
CODE_CHARS = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"  # no 0/O, 1/I

log = logging.getLogger("rooms")


def parse_kv(body):
    out = {}
    for line in body.decode("utf-8", "replace").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def kv(**fields):
    return "".join("%s=%s\n" % (k, v) for k, v in fields.items()).encode()


def clean_name(s):
    s = "".join(ch for ch in s if ch.isalnum() or ch in " -_.")
    s = s.strip()[:16]
    return s or "Pilot"


class Client:
    def __init__(self, server, reader, writer):
        self.server = server
        self.reader = reader
        self.writer = writer
        peer = writer.get_extra_info("peername") or ("?", 0)
        self.ip = peer[0]
        self.name = "Pilot"
        self.version = None
        self.room = None
        self.ping_ms = 0
        self.ping_sent = 0.0
        self.pings = []  # the last few round trips: ping_ms is their median, so one Wi-Fi spike doesn't count
        self.closed = False
        self.timed_ok = False  # its game can play a timed match (0.2.32 and later)
        self.lag_ok = False  # its game sends MSG_LAG: it also reads the longer MSG_GONE (0.2.31 and later)

    async def send(self, mtype, body=b""):
        if self.closed:
            return
        try:
            self.writer.write(struct.pack(">BI", mtype, len(body)) + body)
            await self.writer.drain()
        except (ConnectionError, OSError):
            self.close()

    def send_nowait(self, data):
        if self.closed:
            return
        try:
            self.writer.write(data)
        except (ConnectionError, OSError):
            self.close()

    def close(self):
        if self.closed:
            return
        self.closed = True
        try:
            self.writer.close()
        except Exception:
            pass

    async def error(self, text):
        await self.send(L_ERROR, kv(text=text))


def percentile(values, q):
    v = sorted(values)
    return v[min(len(v) - 1, int(len(v) * q))]


class Timed:
    """A timed match (0.2.32 and later): nobody waits for a late player.

    The server decides every frame's inputs and sends them to all the games as one message (MSG_FRAME), so they stay
    identical whatever arrives late. Each game says which frame it is at (its progress) with every input. When the
    game furthest ahead starts frame f, the server closes frame f + lead with what it has: a player whose input isn't
    here gets their last buttons again (buttons pressed too late still count on the next frame). So the pace is that of
    the players who keep up; one with a slow connection only feels their own delay, and a game that fell behind has
    the inputs waiting for it and runs faster until it caught up. `lead` covers the round trip of the players with
    a normal connection.

    While a stage loads (the games say so: the flag is the same on every copy for the same frame) the frames do wait
    for everyone, for LOAD_WAIT_S at most, so that a match starts for all at once.

    A computer that can't run the game at full speed falls further and further behind. In a public room with others
    left to play it's taken out; in a private room or with two players the match slows to its speed instead (hold),
    until it has gone at full speed for a while. A slow connection never does that: it's late by the same amount all the time."""

    LEAD_MIN, LEAD_MAX = 2, 8
    LEAD_FIT_MIN = 3  # (a frame or so for the odd late packet; at 30 fps a frame is twice as long, so 2 will do)
    NORMAL_RTT_MS = 140    # connections slower than this don't raise everyone's lead
    HOLD_FRAMES = 30       # a silent player's last buttons are held this long, then let go
    LOAD_WAIT_S = 8.0
    WARN_S, OUT_S = 3.0, 10.0  # a game this far behind is told; one this far behind for OUT_FOR_S is taken out
    OUT_FOR_S = 10.0
    HOLD_BEHIND, HOLD_FOR_S = 90, 2.0  # (private) this many frames later than its connection explains, for this long
    HOLD_GROWS = 12        # or: this many, and more each second for two seconds while it runs (a slow computer, not a freeze)
    HOLD_FREE_S = 10       # full speed for this long: the match doesn't go at that computer's speed any longer
    HOLD_SLACK = 2         # and the frames it's then kept within, past what the lead covers: each adds to its player's delay
    MAX_BACKLOG = 1 << 20  # bytes waiting to be sent to one game: its connection is as good as gone
    IDLE = bytes(12)

    def __init__(self, server, room, fps60, lead):
        n = len(room.players)
        self.server, self.room, self.n = server, room, n
        self.fps = 59.94 if fps60 else 29.97
        self.lead = max(self.LEAD_MIN, min(self.LEAD_MAX, lead))
        self.clients = list(room.players)
        self.next = 0                    # the first frame not closed yet
        self.prog = [-1] * n             # the frame each game is at
        self.inputs = [{} for _ in range(n)]
        self.last = [self.IDLE] * n
        self.pressed = [0] * n           # buttons that came too late: added to the next frame
        self.missed = [0] * n            # frames in a row without an input
        self.gone = 0
        self.settled = {}                # frame -> 0 while loading
        self.offs = [[] for _ in range(n)]  # a game's frame less the first open one, when its input arrives
        self.off = [-self.lead] * n
        self.usual = [0.0] * n           # frames behind the furthest, normally
        self.forgiven = [False] * n      # not waited for any longer in this load
        self.blocked = None
        self.rtts = [[] for _ in range(n)]
        self.lead_low = 0
        self.spare = [None] * n          # (0.2.33) frames each game had to spare in its last second, plus 1; 0: it waited
        self.spares = []                 # the least of them, second by second
        self.lead_wait = 0               # seconds until the lead may go down again
        self.lead_back = 10
        self.lates = []                  # the last 15 seconds: frames came too late?
        self.fitted = False
        self.behind_since = [None] * n
        self.warned = [-1e9] * n
        self.repeats = [0] * n
        self.hold = [None] * n           # the most frames this game may be behind now, when the match keeps its pace
        self.slow_since = [None] * n
        self.trail = [[] for _ in range(n)]  # (time, frames behind, its frame) of the last seconds
        self.pace = []                   # (time, the furthest game's frame) of the last seconds of a hold
        self.moved = [0.0] * n           # when the game last got on (a frozen one isn't held for)
        self.begun = False
        self.task = asyncio.ensure_future(self.ticker())

    def active(self):
        return [i for i in range(self.n) if not self.gone >> i & 1]

    def got_input(self, slot, body):
        if len(body) < 23 or self.gone >> slot & 1:
            return
        frame, = struct.unpack_from(">I", body, 0)
        pad, flags = bytes(body[5:17]), body[18]
        prog, = struct.unpack_from(">I", body, 19)
        if prog > self.next or frame > self.next + 600:  # (a game can't be past the frames it was sent)
            return
        if len(body) > 23:
            self.spare[slot] = body[23]
        if frame >= self.next:
            self.inputs[slot][frame] = pad
        else:  # too late: these are the buttons from now on, and none pressed is lost
            self.pressed[slot] |= (pad[0] << 8 | pad[1])
            self.last[slot] = pad
            self.missed[slot] = 0
        if prog > self.prog[slot]:
            if self.hold[slot] is not None:  # close in on it gently: the others run at 3/4 of its speed meanwhile
                self.hold[slot] = max(1, self.explained(slot) - self.lead + self.HOLD_SLACK, self.hold[slot] - 0.25 * (prog - self.prog[slot]))
            self.moved[slot] = time.monotonic()
            self.prog[slot] = prog
            self.settled.setdefault(prog, flags & 1)
            o = self.offs[slot]
            o.append(prog - self.next)
            if len(o) >= 60:
                self.off[slot] = percentile(o, 0.1)
                del o[:30]
        self.pump()

    def explained(self, slot):
        """frames this game is behind just because of its connection"""
        return percentile(self.rtts[slot], 0.7) * self.fps / 1000 if self.rtts[slot] else 0

    def held(self, trig):
        now = time.monotonic()
        return any(self.hold[i] is not None and trig - self.prog[i] > self.hold[i] and now - self.moved[i] < 1
                   for i in self.active())

    def pump(self):
        act = self.active()
        if not act:
            return
        if not self.begun:
            if any(self.prog[i] < 0 for i in act):
                return  # the first frame waits for every game
            self.begun = True
        ahead = max(self.prog[i] for i in act)
        while self.next <= ahead + self.lead:
            trig = self.next - self.lead
            if trig >= 0 and not self.settled.get(trig, 1):
                late = [i for i in act if not self.forgiven[i]
                        and self.prog[i] < trig - 10 - min(90, int(self.usual[i]), int(self.explained(i)) + 5)]
                if late:
                    now = time.monotonic()
                    if self.blocked is None:
                        self.blocked = now
                    if now - self.blocked < self.LOAD_WAIT_S:
                        return
                    for i in late:
                        self.forgiven[i] = True
                        log.info("room %s: not waiting for player %d's stage any longer", self.room.code, i + 1)
            elif trig >= 0:
                self.forgiven = [False] * self.n
                if self.held(trig):
                    return
            self.blocked = None
            self.close_frame(ahead)

    def close_frame(self, ahead):
        f = self.next
        out = bytearray(struct.pack(">IBB", f, self.lead, self.gone))
        for i in range(self.n):
            if self.gone >> i & 1:
                pad = self.IDLE
            else:
                pad = self.inputs[i].pop(f, None)
                if pad is None:
                    if f >= self.lead:
                        self.repeats[i] += 1
                    self.missed[i] += 1
                    pad = self.last[i] if self.missed[i] <= self.HOLD_FRAMES else self.IDLE
                else:
                    self.missed[i] = 0
                    self.last[i] = pad
                if self.pressed[i]:
                    pad = bytes([pad[0] | self.pressed[i] >> 8, pad[1] | self.pressed[i] & 0xFF]) + pad[2:]
                    self.pressed[i] = 0
            out += pad + struct.pack(">Hh", min(65535, max(0, ahead - self.prog[i])), max(-32000, min(32000, self.off[i])))
        self.settled.pop(f - self.lead - 60, None)
        self.next = f + 1
        data = struct.pack(">BI", MSG_FRAME, len(out)) + bytes(out)
        for i in self.active():
            self.clients[i].send_nowait(data)

    def leave(self, slot, cause):
        """before the others are told: the frame from which this player's controller is idle"""
        self.gone |= 1 << slot
        self.inputs[slot].clear()
        return self.next

    def got_ping(self, slot, body):
        if len(body) == 4:
            ms = (int(time.monotonic() * 1000) - struct.unpack(">I", body)[0]) & 0xFFFFFFFF
            if ms < 60000:
                self.rtts[slot] = (self.rtts[slot] + [ms])[-12:]

    def tune_lead(self):
        """once a second: the lead covers the normal connections' round trips. It starts from the pings, with a frame
        and a half more; games that say how many frames they really had to spare (0.2.33) then bring it down to what
        they need, since every frame of it is a frame between pressing a button and seeing it."""
        normal, spare = [], []
        for i in self.active():
            if len(self.rtts[i]) >= 5:
                ms = percentile(self.rtts[i], 0.7)
                if ms <= self.NORMAL_RTT_MS:
                    normal.append(ms)
                    if self.spare[i] is not None:
                        spare.append(self.spare[i])
        if not normal:
            return
        want = max(self.LEAD_MIN, min(self.LEAD_MAX, int(max(normal) * self.fps / 1000 + 1.5 + 0.999)))
        if any(self.hold[i] is not None for i in self.active()):
            # the match goes at a slow computer's speed: the others wait for that, not for their connections
            want = max(self.LEAD_MIN, min(self.LEAD_MAX, int(max(normal) * self.fps / 1000 + 0.5 + 0.999)))
            self.lead += (want > self.lead) - (want < self.lead)
            self.spares, self.lates = [], []
            return
        if spare:
            if 255 not in spare:
                self.fitted = True
                self.fit_lead(min(spare))
            else:  # loading, or catching up: nothing to go by but the pings
                self.spares = []
                self.lead = max(self.lead, want - 2 if self.fitted else want)
            return
        if want > self.lead:
            self.lead += 1
            self.lead_low = 0
        elif want < self.lead:
            self.lead_low += 1
            if self.lead_low >= 5:
                self.lead -= 1
                self.lead_low = 0
        else:
            self.lead_low = 0

    def fit_lead(self, least):
        self.spares = (self.spares + [least])[-4:]
        self.lead_wait = max(0, self.lead_wait - 1)
        self.lates = (self.lates + [least == 0])[-15:]
        if self.spares[-3:].count(0) >= 2 or sum(self.lates) >= 3:
            # frames came too late in two of the last 3 seconds, or three of the last 15
            self.lates = []
            if self.lead < self.LEAD_MAX:
                self.lead += 1
            self.spares = []
            self.lead_wait = self.lead_back  # each time it was too low, it takes longer before the next try
            self.lead_back = min(40, self.lead_back * 2)
        elif len(self.spares) == 4 and min(self.spares) >= 2 and not self.lead_wait and self.lead > (
                self.LEAD_FIT_MIN if self.fps > 45 else 2):
            self.lead -= 1
            self.spares = []

    def falls_behind(self, i):
        t = self.trail[i]
        return (len(t) == 3 and t[-1][1] >= self.explained(i) + self.HOLD_GROWS
                and all(b[1] > a[1] and b[2] - a[2] >= 0.3 * self.fps * (b[0] - a[0]) for a, b in zip(t, t[1:])))

    async def check_behind(self):
        now = time.monotonic()
        act = self.active()
        ahead = max(self.prog[i] for i in act)
        steady = self.settled.get(ahead, 1)
        if not steady or all(h is None for h in self.hold):
            self.pace = []
        else:
            self.pace = (self.pace + [(now, ahead)])[-self.HOLD_FREE_S - 1:]
            t, f = self.pace[0]
            if len(self.pace) > self.HOLD_FREE_S and ahead - f >= 0.985 * self.fps * (now - t):
                self.hold = [None] * self.n
                self.pace = []
                log.info("room %s: the match is at full speed again", self.room.code)
        for i in act:
            behind = ahead - self.prog[i]
            self.trail[i] = (self.trail[i] + [(now, behind, self.prog[i])])[-3:] if steady else []
            if steady and behind < 90:
                self.usual[i] += (behind - self.usual[i]) * (0.7 if behind > self.usual[i] else 0.1)
            s = behind / self.fps
            c = self.clients[i]
            transport = c.writer.transport if hasattr(c.writer, "transport") else None
            if transport is not None and transport.get_write_buffer_size() > self.MAX_BACKLOG:
                log.info("room %s: player %d doesn't read any more", self.room.code, i + 1)
                await self.server.leave_room(c, slow=CAUSE_PING)
                c.close()
                continue
            cause = CAUSE_PING if self.rtts[i] and percentile(self.rtts[i], 0.5) >= SLOW_PING_MS else CAUSE_SPEED
            keep = not self.room.public or len(self.active()) < 3  # nobody is taken out here
            if keep:
                self.behind_since[i] = None
                falls = self.falls_behind(i)
                if not steady or self.hold[i] is not None or not falls and behind < self.explained(i) + self.HOLD_BEHIND:
                    self.slow_since[i] = None
                elif self.slow_since[i] is None and not falls:
                    self.slow_since[i] = now
                elif falls or now - self.slow_since[i] >= self.HOLD_FOR_S and now - self.moved[i] < 1:
                    self.hold[i] = float(behind)
                    if now - self.warned[i] < LAG_WARN_S:
                        continue
                    self.warned[i] = now
                    log.info("room %s: %s (player %d) can't keep up: the match goes at their speed", self.room.code, c.name, i + 1)
                    m = bytes([2, CAUSE_SPEED, i]) + c.name.encode("ascii", "replace")[:16]
                    for k in self.active():
                        self.clients[k].send_nowait(struct.pack(">BI", MSG_LAG, len(m)) + m)
                continue
            if s > self.WARN_S and steady and now - self.warned[i] > LAG_WARN_S:
                self.warned[i] = now
                log.info("room %s: %s (player %d) is %.1f s behind the others", self.room.code, c.name, i + 1, s)
                c.send_nowait(struct.pack(">BI", MSG_LAG, 3) + bytes([2, cause, i]))
            if s <= self.OUT_S:
                self.behind_since[i] = None
            elif self.behind_since[i] is None:
                self.behind_since[i] = now
            elif now - self.behind_since[i] > self.OUT_FOR_S:
                log.info("room %s: %s (player %d) is taken out: %.1f s behind the others", self.room.code, c.name, i + 1, s)
                c.send_nowait(struct.pack(">BI", MSG_LAG, 2) + bytes([1, cause]))
                await self.server.leave_room(c, slow=cause)

    async def ticker(self):
        n = 0
        try:
            while self.room.players:
                await asyncio.sleep(0.1)
                if not self.begun:
                    self.pump()
                    continue
                n += 1
                self.pump()  # (a load's wait can run out with nobody sending)
                if n % 5 == 0:
                    now = struct.pack(">I", int(time.monotonic() * 1000) & 0xFFFFFFFF)
                    for i in self.active():
                        self.clients[i].send_nowait(struct.pack(">BI", MSG_TPING, 4) + now)
                if n % 10 == 0 and self.active():
                    self.tune_lead()
                    await self.check_behind()
                if n % 300 == 0:
                    log.info("room %s: frame %d, lead %d; %s", self.room.code, self.next, self.lead, "; ".join(
                        "player %d: ping %d ms, usually %d behind, %d inputs late" % (
                            i + 1, percentile(self.rtts[i], 0.5) if self.rtts[i] else 0, self.usual[i], self.repeats[i])
                        for i in self.active()))
                    self.repeats = [0] * self.n
        except asyncio.CancelledError:
            pass
        except Exception:
            log.exception("room %s: the match's clock stopped", self.room.code)


class Room:
    def __init__(self, code, public, max_players, host):
        self.code = code
        self.public = public
        self.max = max_players
        self.players = [host]  # slot = index; the host is slot 0
        self.started = False
        self.launching = False  # started from the game's menu: waiting for the players' games to restart
        self.tokens = []
        self.slots = []         # the restarted games, by slot
        self.delay = 4
        self.created = time.time()
        self.started_at = 0.0
        self.lobby_pings = []   # by slot, measured in the room before the start (restarted games aren't pinged)
        self.lag = []           # (time, reporter slot, [ms waited on slot 0..3])
        self.lag_warned = -1e9
        self.fps60 = True
        self.timed = None       # a Timed, when every game knows how
        self.setup_bytes = 0

    def open(self):
        return not self.started and not self.launching and len(self.players) < self.max

    def line(self):
        h = self.players[0]
        return "room code=%s host=%s players=%d max=%d ping=%d\n" % (
            self.code, h.name.replace(" ", "_"), len(self.players), self.max, h.ping_ms)

    def state(self, for_client):
        names = ",".join(p.name.replace(",", " ") for p in self.players)
        pings = ",".join(str(p.ping_ms) for p in self.players)
        return kv(code=self.code, public=int(self.public), max=self.max, slot=self.players.index(for_client),
                  names=names, pings=pings)


class Server:
    def __init__(self):
        self.clients = set()
        self.rooms = {}

    def new_code(self):
        while True:
            code = "".join(random.choice(CODE_CHARS) for _ in range(5))
            if code not in self.rooms:
                return code

    async def broadcast_state(self, room):
        for p in list(room.players):
            await p.send(L_STATE, room.state(p))

    async def lag_report(self, room, c, body):
        """MSG_LAG: how long this game waited on each player's input in the last second. A player the others keep
        waiting on (a slow connection, or a computer that can't keep up) is taken out so the rest play on smoothly.
        Not in a private room, nor with two players: there everyone is only told who the match is waiting on."""
        c.lag_ok = True
        if len(body) < 8 or c not in room.players:
            return
        now = time.monotonic()
        me = room.slots.index(c) if c in room.slots else room.players.index(c)
        waited = list(struct.unpack(">4H", body[:8]))
        room.lag = [e for e in room.lag if now - e[0] < LAG_WINDOW_S] + [(now, me, waited)]
        if now - room.started_at < LAG_GRACE_S:
            return
        playing = {(room.slots.index(p) if p in room.slots else room.players.index(p)): p for p in room.players}
        if len(playing) < 2:
            return
        warn_only = not room.public or len(playing) < 3
        if warn_only and now - room.lag_warned < LAG_WARN_S:
            return
        def ping(slot):
            lobby = room.lobby_pings[slot] if slot < len(room.lobby_pings) else 0
            return max(lobby, live_rtt_ms(playing[slot]))
        # caused[x]: the most any other player waited on x in the window; waits[x]: what x itself waited
        caused, waits = {}, {}
        for slot in playing:
            per_reporter = {}
            for t, r, w in room.lag:
                if r != slot and r in playing:
                    per_reporter[r] = per_reporter.get(r, 0) + w[slot]
            caused[slot] = max(per_reporter.values()) if per_reporter else 0
            waits[slot] = sum(sum(w) for t, r, w in room.lag if r == slot)
        bad = [x for x in playing if caused[x] > LAG_LIMIT_MS]
        if not bad:
            return
        # two games waiting on each other: the slow connection is the one with the high ping. A game the others wait
        # on that doesn't wait itself is a computer that can't keep up.
        bad.sort(key=lambda x: (ping(x), caused[x] - waits[x]), reverse=True)
        x = bad[0]
        if not (ping(x) >= SLOW_PING_MS or waits[x] * 2 < caused[x]):
            return
        if len(bad) > 1 and ping(x) < 2 * ping(bad[1]) and waits[x] * 2 >= caused[x]:
            return  # nobody clearly to blame
        victim = playing[x]
        cause = CAUSE_PING if ping(x) >= SLOW_PING_MS or waits[x] * 2 >= caused[x] else CAUSE_SPEED
        if warn_only:
            log.info("room %s: waiting on %s (player %d): the others waited %d ms on them in %d s (ping %d ms, waited %d ms)",
                     room.code, victim.name, x + 1, caused[x], LAG_WINDOW_S, ping(x), waits[x])
            room.lag_warned = now
            for p in room.players:
                await p.send(MSG_LAG, bytes([2, cause, x]) + victim.name.encode("ascii", "replace")[:16])
            return
        log.info("room %s: %s (player %d) is taken out: the others waited %d ms on them in %d s (ping %d ms, waited %d ms)",
                 room.code, victim.name, x + 1, caused[x], LAG_WINDOW_S, ping(x), waits[x])
        room.lag = []
        await victim.send(MSG_LAG, bytes([1, cause]))
        await self.leave_room(victim, slow=cause)

    async def leave_room(self, c, kicked=False, slow=0):
        room = c.room
        if not room:
            return
        c.room = None
        if room.launching:
            # a restarted game dropped before everyone was back: the match can't start
            log.info("room %s: %s left while the match was starting; ending it", room.code, c.name)
            await self.end_launch(room, "A player left while the match was starting")
            return
        if room.started:
            # the others play on: their games treat the player's controller as idle from the last input passed on
            # (this message comes after it on every connection, so all the games agree where that is)
            slot = room.slots.index(c) if c in room.slots else room.players.index(c)
            if room.timed:
                slot = room.timed.clients.index(c)
            if c in room.players:
                room.players.remove(c)
            log.info("room %s: %s (player %d) left the match; %d still playing", room.code, c.name, slot + 1,
                     len(room.players))
            if not room.players:
                self.rooms.pop(room.code, None)
                log.info("room %s closed", room.code)
                return
            if room.timed:
                frame = room.timed.leave(slot, slow)
                data = struct.pack(">BI", MSG_GONE, 6) + bytes([slot, slow]) + struct.pack(">I", frame)
                for p in room.players:
                    p.send_nowait(data)
                room.timed.pump()  # (it may have been what a frame waited for)
                return
            data = struct.pack(">BI", MSG_GONE, 2) + bytes([slot, slow])
            old = struct.pack(">BI", MSG_GONE, 1) + bytes([slot])  # (0.2.30's games read only this)
            for p in room.players:
                p.send_nowait(data if p.lag_ok else old)
            return
        if c in room.players:
            room.players.remove(c)
        if kicked:
            await c.send(L_KICKED, kv(code=room.code))
        if not room.players:
            self.rooms.pop(room.code, None)
            log.info("room %s closed", room.code)
            return
        await self.broadcast_state(room)

    async def end_launch(self, room, why):
        if self.rooms.get(room.code) is room:
            del self.rooms[room.code]
        room.launching = False
        for p in room.slots:
            if p is not None:
                p.room = None
                await p.error(why)
                p.close()

    async def launch_timeout(self, room):
        await asyncio.sleep(LAUNCH_WAIT_S)
        if room.launching:
            log.info("room %s: not every player came back; ending it", room.code)
            await self.end_launch(room, "Not every player's game came back")

    async def rejoin(self, c, ticket):
        """a restarted game, with its ticket: CODE:slot:token"""
        try:
            code, slot, token = ticket.split(":")
            slot = int(slot)
        except ValueError:
            await c.error("That match isn't starting any more")
            return
        room = self.rooms.get(code)
        if (not room or not room.launching or not 0 <= slot < len(room.tokens) or room.slots[slot] is not None
                or not secrets.compare_digest(room.tokens[slot], token)):
            await c.error("That match isn't starting any more")
            return
        room.slots[slot] = c
        c.room = room
        log.info("room %s: player %d is back (%d of %d)", room.code, slot + 1,
                 sum(p is not None for p in room.slots), len(room.slots))
        if all(p is not None for p in room.slots):
            room.players = list(room.slots)
            room.launching = False
            room.started = True
            room.started_at = time.monotonic()
            await self.send_started(room)

    async def send_started(self, room):
        timed = all(p.timed_ok for p in room.players)
        if timed:
            room.timed = Timed(self, room, room.fps60, room.delay)
        for i, p in enumerate(list(room.players)):
            await p.send(L_STARTED, kv(slot=i, players=len(room.players), delay=room.delay, timed=int(timed)))

    async def create(self, c, public, max_players):
        if len(self.rooms) >= MAX_ROOMS:
            await c.error("The server is full: try again later")
            return
        room = Room(self.new_code(), public, max_players, c)
        self.rooms[room.code] = room
        c.room = room
        log.info("room %s created by %s (%s, %d players)", room.code, c.name, "public" if public else "private",
                 max_players)
        await self.broadcast_state(room)

    async def join(self, c, code):
        room = self.rooms.get(code.upper().replace("-", "").strip())
        if not room:
            await c.error("No room with that code")
            return
        if room.players[0].version != c.version:
            await c.error("That room plays another version of the game")
            return
        if room.started:
            await c.error("That match has already started")
            return
        if len(room.players) >= room.max:
            await c.error("That room is full")
            return
        room.players.append(c)
        c.room = room
        log.info("room %s: %s joined (%d/%d)", room.code, c.name, len(room.players), room.max)
        await self.broadcast_state(room)

    async def quick(self, c):
        best = None
        for room in self.rooms.values():
            if room.public and room.open() and room.players[0].version == c.version:
                # not a room where this player's connection and the room's are far apart (a slow one holds everyone
                # back): with every ping under SLOW_PING_MS, or everyone over it
                me_slow = c.ping_ms >= MATCH_SPLIT_MS
                if c.ping_ms and any((p.ping_ms >= MATCH_SPLIT_MS) != me_slow for p in room.players if p.ping_ms):
                    continue
                # the fullest room first (it starts soonest), then the lowest ping
                key = (-len(room.players), max(p.ping_ms for p in room.players) + c.ping_ms)
                if best is None or key < best[0]:
                    best = (key, room)
        if best:
            await self.join(c, best[1].code)
        else:
            await self.create(c, True, 4)

    async def start(self, c, fields):
        room = c.room
        if not room or room.players[0] is not c or room.started:
            return
        if len(room.players) < 2:
            await c.error("Wait for at least one more player")
            return
        fps60 = room.fps60 = fields.get("fps60") == "1"
        frame_ms = 1000.0 / (60 if fps60 else 30)
        # an input crosses the server: the sender's half round trip plus the receiver's
        halves = sorted((p.ping_ms / 2.0 for p in room.players), reverse=True)
        worst = halves[0] + halves[1]
        # (the games then tune it themselves, each its own, within the same cap)
        delay = max(2, min(MAX_DELAY, int(worst / frame_ms + 0.999) + 1))
        room.delay = delay
        room.lobby_pings = [p.ping_ms for p in room.players]
        log.info("room %s starts: %d players, pings %s, input delay %d frames", room.code, len(room.players),
                 [p.ping_ms for p in room.players], delay)
        if fields.get("launch") == "1":
            # from the game's menu: every game restarts and comes back with a ticket
            room.launching = True
            room.tokens = [secrets.token_hex(8) for _ in room.players]
            room.slots = [None] * len(room.players)
            for slot, p in enumerate(room.players):
                p.room = None  # this connection ends when the game restarts
                await p.send(L_LAUNCH, kv(ticket="%s:%d:%s" % (room.code, slot, room.tokens[slot])))
            asyncio.ensure_future(self.launch_timeout(room))
            return
        room.started = True
        room.started_at = time.monotonic()
        await self.send_started(room)

    async def game_msg(self, c, mtype, body):
        room = c.room
        if not room or not room.started:
            return
        if mtype == MSG_LAG:
            await self.lag_report(room, c, body)
            return
        if mtype == MSG_STATS:  # just for the log
            text = "".join(ch for ch in body[:260].decode("ascii", "replace") if ch.isprintable())
            log.info("room %s: %s: %s; ping %d ms", room.code, c.name, text, live_rtt_ms(c))
            return
        if room.timed and mtype == MSG_INPUT:
            room.timed.got_input(room.timed.clients.index(c), body)
            return
        if mtype == MSG_TPING:
            if room.timed:
                room.timed.got_ping(room.timed.clients.index(c), body)
            return
        slot = room.players.index(c)
        if mtype in (MSG_SETTINGS, MSG_FILE, MSG_START):
            if slot != 0:
                return  # only the host sets the match up
            room.setup_bytes += len(body)
            if room.setup_bytes > MAX_SETUP_BYTES:
                await self.leave_room(c)
                return
        data = struct.pack(">BI", mtype, len(body)) + body
        for p in room.players:
            if p is not c:
                p.send_nowait(data)
        if room.timed and mtype not in (MSG_SETTINGS, MSG_FILE, MSG_START):
            return  # never wait for one player's connection
        for p in list(room.players):
            if p is not c and not p.closed:
                try:
                    await p.writer.drain()
                except (ConnectionError, OSError):
                    p.close()

    async def handle(self, c, mtype, body):
        if c.version is None and mtype != L_HELLO:
            c.close()
            return
        if mtype in GAME_TYPES:
            await self.game_msg(c, mtype, body)
            return
        f = parse_kv(body)
        if mtype == L_HELLO:
            c.version = f.get("version", "?")[:32]
            c.name = clean_name(f.get("name", "Pilot"))
            c.timed_ok = f.get("timed") == "1"
            await c.send(L_WELCOME, kv(name=c.name))
            if f.get("ticket"):
                await self.rejoin(c, f["ticket"])
                return
            c.ping_sent = time.monotonic()
            await c.send(L_PING)
        elif mtype == L_PONG:
            if c.ping_sent:
                c.pings = (c.pings + [int((time.monotonic() - c.ping_sent) * 1000)])[-7:]
                old = c.ping_ms
                c.ping_ms = sorted(c.pings)[len(c.pings) // 2]
                c.ping_sent = 0.0
                room = c.room
                if room and not room.started and not room.launching and abs(c.ping_ms - old) >= 10:
                    await self.broadcast_state(room)  # the room screen shows everyone's ping
        elif mtype == L_LIST:
            lines = [r.line() for r in self.rooms.values() if r.public and r.open() and r.players[0].version == c.version]
            lines.sort(key=lambda l: int(l.rsplit("ping=", 1)[1]))
            await c.send(L_ROOMS, ("".join(lines[:50]) + "me ping=%d\n" % c.ping_ms).encode())
        elif c.room and (c.room.started or c.room.launching):
            return
        elif mtype == L_CREATE:
            await self.leave_room(c)
            try:
                mx = max(2, min(4, int(f.get("max", "4"))))
            except ValueError:
                mx = 4
            await self.create(c, f.get("public", "1") == "1", mx)
        elif mtype == L_JOIN:
            await self.leave_room(c)
            await self.join(c, f.get("code", ""))
        elif mtype == L_QUICK:
            await self.leave_room(c)
            await self.quick(c)
        elif mtype == L_LEAVE:
            await self.leave_room(c)
        elif mtype == L_KICK:
            room = c.room
            try:
                slot = int(f.get("slot", "-1"))
            except ValueError:
                slot = -1
            if room and room.players[0] is c and 0 < slot < len(room.players):
                victim = room.players[slot]
                log.info("room %s: %s kicked %s", room.code, c.name, victim.name)
                await self.leave_room(victim, kicked=True)
        elif mtype == L_START:
            await self.start(c, f)

    async def pinger(self, c):
        """measure each lobby connection's round trip: often at first, then every 2 seconds"""
        try:
            n = 0
            while not c.closed and not (c.room and c.room.started):
                n += 1
                await asyncio.sleep(0.5 if n < 6 else 2)
                if c.closed or (c.room and c.room.started):
                    break
                if c.ping_sent and time.monotonic() - c.ping_sent < 3:
                    continue  # the last one hasn't come back yet (its answer would count against this one)
                c.ping_sent = time.monotonic()
                await c.send(L_PING)
        except asyncio.CancelledError:
            pass

    async def serve_client(self, reader, writer):
        c = Client(self, reader, writer)
        same_ip = sum(1 for o in self.clients if o.ip == c.ip)
        if len(self.clients) >= MAX_CLIENTS or same_ip >= MAX_PER_IP:
            c.close()
            return
        self.clients.add(c)
        sock = writer.get_extra_info("socket")
        if sock is not None:
            try:
                import socket
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                pass
        ping_task = asyncio.ensure_future(self.pinger(c))
        try:
            while not c.closed:
                timeout = GAME_IDLE_S if c.room and c.room.started else LOBBY_IDLE_S
                head = await asyncio.wait_for(reader.readexactly(5), timeout)
                mtype, length = struct.unpack(">BI", head)
                limit = MAX_GAME_MSG if mtype in GAME_TYPES else MAX_LOBBY_MSG
                if length > limit:
                    break
                body = await asyncio.wait_for(reader.readexactly(length), timeout) if length else b""
                await self.handle(c, mtype, body)
        except (asyncio.IncompleteReadError, asyncio.TimeoutError, ConnectionError, OSError):
            pass
        finally:
            ping_task.cancel()
            await self.leave_room(c)
            self.clients.discard(c)
            c.close()


def local_addresses():
    """this machine's IPv4 addresses on its networks (not loopback or self-assigned)"""
    import socket
    found = []
    try:
        for a in socket.gethostbyname_ex(socket.gethostname())[2]:
            if not a.startswith(("127.", "169.254.")) and a not in found:
                found.append(a)
    except OSError:
        pass
    try:  # the address used to reach other networks (no packet is sent)
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.connect(("192.0.2.1", 9))
        a = u.getsockname()[0]
        u.close()
        if not a.startswith(("127.", "0.")) and a not in found:
            found.insert(0, a)
    except OSError:
        pass
    return found


class Discord:
    """Posts in a Discord channel when a public room opens, so others know to join (--discord-webhook-file). One
    message per room, changed as players join, the match starts or the room closes. Players' names aren't posted.

    The webhook's address is a secret (whoever has it can post): it's only in that file, and never logged. The file
    may be written or removed while the server runs."""
    OPEN_S = 10         # a room is posted once it has been open this long: many are closed again within seconds
    HOST_GAP_S = 300    # one address gets at most one new message in this time
    GAP_S = 15          # ...and everyone together
    TICK_S = 3

    def __init__(self, server, path):
        self.server = server
        self.path = path
        self.posts = {}         # room -> [message ID, the text it has]
        self.seen = set()       # rooms posted or left out
        self.hosts = {}         # address -> when it last got a message
        self.last = -1e9
        self.quiet_until = 0.0  # Discord asked to wait, or an error

    def url(self):
        try:
            with open(self.path, encoding="ascii") as f:
                u = f.read().strip()
        except (OSError, ValueError):
            return None
        ok = ("https://discord.com/api/webhooks/", "https://discordapp.com/api/webhooks/", "http://127.0.0.1:")
        return u if u.startswith(ok) and not any(ch.isspace() for ch in u) else None

    def request(self, method, url, text):
        """(in a thread) the reply, or None; never raises"""
        body = json.dumps({"content": text, "allowed_mentions": {"parse": []}}).encode()
        req = urllib.request.Request(url, body, {"Content-Type": "application/json", "User-Agent": "sfa-room-server/1.0"},
                                     method=method)
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                return json.loads(resp.read(65536) or b"{}")
        except urllib.error.HTTPError as e:
            wait = 60.0
            if e.code == 429:
                try:
                    wait = min(600.0, max(1.0, float(e.headers.get("Retry-After", "60"))))
                except ValueError:
                    pass
            self.quiet_until = time.monotonic() + wait
            log.info("discord: error %d; trying again in %d s", e.code, wait)
            return {} if method == "PATCH" and e.code == 404 else None  # (someone deleted the message)
        except Exception as e:  # (the kind only: the text could hold the address)
            self.quiet_until = time.monotonic() + 60
            log.info("discord: %s; trying again in 60 s", type(e).__name__)
            return None

    def text(self, room):
        """what the room's message should say, and whether that's its last"""
        when = "<t:%d:R>" % int(room.created)
        if room.started or room.launching:
            return "\U0001F680 **Match started** with %d players (room opened %s)" % (
                len(room.slots) or len(room.players), when), True
        if self.server.rooms.get(room.code) is not room:
            return "\u26AA Room closed (it opened %s)" % when, True
        ver = "".join(ch for ch in (room.players[0].version or "") if ch.isalnum() or ch in ".-")
        n = len(room.players)
        return ("\U0001F7E2 **A public VS room is open!** %d of %d players%s\nJoin from **VS Mode > Online**: Quick Match, "
                "Browse Rooms, or the code **%s**. You need version %s. Opened %s." % (
                    n, room.max, "" if n < room.max else " (full)", room.code, ver or "?", when)), False

    async def tick(self):
        url = self.url()
        now = time.monotonic()
        if not url or now < self.quiet_until:
            return
        base, _, query = url.partition("?")
        thread = "".join("&" + q for q in query.split("&") if q.startswith("thread_id="))
        loop = asyncio.get_running_loop()
        for room, post in list(self.posts.items()):
            text, last = self.text(room)
            if text != post[1]:
                got = await loop.run_in_executor(None, self.request, "PATCH", "%s/messages/%s%s" % (
                    base, post[0], thread.replace("&", "?", 1)), text)
                if got is None:
                    return  # again later
                post[1] = text
            if last:
                del self.posts[room]
        self.seen &= set(self.server.rooms.values())
        self.hosts = {ip: t for ip, t in self.hosts.items() if now - t < self.HOST_GAP_S}
        for room in list(self.server.rooms.values()):
            if (not room.public or not room.open() or room in self.seen or time.time() - room.created < self.OPEN_S
                    or now - self.last < self.GAP_S):
                continue
            host = room.players[0].ip
            if host in self.hosts:
                continue
            text, _ = self.text(room)
            got = await loop.run_in_executor(None, self.request, "POST", base + "?wait=true" + thread, text)
            if not got or not str(got.get("id", "")).isdigit():
                return
            self.seen.add(room)
            self.hosts[host] = self.last = now
            self.posts[room] = [str(got["id"]), text]
            log.info("room %s: posted in Discord", room.code)
            return  # (one a tick)

    async def run(self):
        while True:
            try:
                await self.tick()
            except Exception as e:
                log.info("discord: %s", type(e).__name__)
            await asyncio.sleep(self.TICK_S)


async def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=47821)
    ap.add_argument("--no-hint", action="store_true", help="don't print the addresses to enter (a cloud server's are private)")
    ap.add_argument("--discord-webhook-file", metavar="FILE", help="a file with a Discord webhook's address: public "
                    "rooms are posted there as they open")
    args = ap.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s")
    srv = Server()
    server = await asyncio.start_server(srv.serve_client, args.host, args.port)
    log.info("room server listening on %s:%d", args.host, args.port)
    if args.discord_webhook_file:
        srv.discord = asyncio.ensure_future(Discord(srv, args.discord_webhook_file).run())
    addrs = local_addresses()
    if addrs and args.host in ("0.0.0.0", "") and not args.no_hint:
        print()
        print("In the game (VS Mode > Number of Players > Online > Room server), enter:")
        print("  on this PC:                        127.0.0.1")
        for i, a in enumerate(addrs):
            print("  on other devices on this network:  %s%s" % (a, "   (most likely)" if i == 0 and len(addrs) > 1 else ""))
        print("Leave this window open while you play. Ctrl+C stops the server.")
        print(flush=True)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
