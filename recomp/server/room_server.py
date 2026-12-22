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
import logging
import random
import secrets
import struct
import time

# game messages (netplay.c), passed between a started room's players
GAME_TYPES = {1, 2, 3, 4, 5, 7, 8}  # 7: MSG_STATS, 8: MSG_LAG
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
            if c in room.players:
                room.players.remove(c)
            log.info("room %s: %s (player %d) left the match; %d still playing", room.code, c.name, slot + 1,
                     len(room.players))
            if not room.players:
                self.rooms.pop(room.code, None)
                log.info("room %s closed", room.code)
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
            for i, p in enumerate(room.players):
                await p.send(L_STARTED, kv(slot=i, players=len(room.players), delay=room.delay))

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
        fps60 = fields.get("fps60") == "1"
        frame_ms = 1000.0 / (60 if fps60 else 30)
        # an input crosses the server: the sender's half round trip plus the receiver's
        halves = sorted((p.ping_ms / 2.0 for p in room.players), reverse=True)
        worst = halves[0] + halves[1]
        # (the games then tune it themselves, each its own, within the same cap)
        delay = max(2, min(MAX_DELAY, int(worst / frame_ms + 0.999) + 1))
        room.lobby_pings = [p.ping_ms for p in room.players]
        log.info("room %s starts: %d players, pings %s, input delay %d frames", room.code, len(room.players),
                 [p.ping_ms for p in room.players], delay)
        if fields.get("launch") == "1":
            # from the game's menu: every game restarts and comes back with a ticket
            room.launching = True
            room.delay = delay
            room.tokens = [secrets.token_hex(8) for _ in room.players]
            room.slots = [None] * len(room.players)
            for slot, p in enumerate(room.players):
                p.room = None  # this connection ends when the game restarts
                await p.send(L_LAUNCH, kv(ticket="%s:%d:%s" % (room.code, slot, room.tokens[slot])))
            asyncio.ensure_future(self.launch_timeout(room))
            return
        room.started = True
        room.started_at = time.monotonic()
        for slot, p in enumerate(room.players):
            await p.send(L_STARTED, kv(slot=slot, players=len(room.players), delay=delay))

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
        for p in room.players:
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


async def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=47821)
    ap.add_argument("--no-hint", action="store_true", help="don't print the addresses to enter (a cloud server's are private)")
    args = ap.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s")
    srv = Server()
    server = await asyncio.start_server(srv.serve_client, args.host, args.port)
    log.info("room server listening on %s:%d", args.host, args.port)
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
