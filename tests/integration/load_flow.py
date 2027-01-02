"""A saved game loads in the game through retail's Load dialog path.

CTest: data.load_flow. Plays a short game headless and saves it (`--save`,
`--save-at`) into a temporary user folder, as `savegames/Player/flow.oscsave`,
then runs `--user-dir <folder> --load-flow-test`. The engine lists the folder
with GetSpecialFiles, refuses a missing save as 'CantOpen', and loads the
listed one with LoadSavedGame, as retail's Load dialog does. Offscreen, the
game is restored from the save's snapshot at the saved tick (checked against
the save; the UI never takes it for a replay), plays on, and is saved again
with InternalSaveGame;
the new save must hold the whole game, and a save outside the folder is
refused. Then, as a player might go on: the new save loads from inside the
game, as the game menu's Load dialog loads it, with the two selection sets
made before it was saved (their units by id, the control group panel's
group, a unit's sets by name); the game returns to the lobby
(ReturnToLobby); and the first save loads from the front end again. Each
game starts in a fresh UI Lua state, and no Lua error may happen.

Then the same flow runs on a copy of the new save whose snapshot is damaged
past its outer check (its Lua heap's own hash fails, after the sim's C++
state was already replaced): each load of it must fall back to booting the
game again and catching up from the history, and pass all the same. That
save was made in a loaded game, so its history holds the load's post-load:
the catch-up replays it, and the game's interface must still wait for the
new load's own.

With `--by-replay` (CTest: data.load_flow_by_replay), the game's own loads
are given --load-by-replay instead: the flow's, and a `--load` the game opens
(`--fast-match`), must each catch up from the save's history, as a headless
load does, and none may restore the snapshot.

Usage:
    load_flow.py [--by-replay] <opensupcom> -- <game args for the first game...>

The game args must run past SAVE_AT. Exits 77 (skipped) when the game has no
data to run on.
"""

from __future__ import annotations

import hashlib
import hmac
import json
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path
from typing import cast

TIMEOUT_SECONDS = 900
SKIPPED = 77
SAVE_AT = 200
LOAD_BY_REPLAY = "--load-by-replay"


def main(argv: list[str]) -> int:
    by_replay = bool(argv) and argv[0] == "--by-replay"
    if by_replay:
        argv = argv[1:]
    if len(argv) < 2 or "--" not in argv:
        print(__doc__, file=sys.stderr)
        return 2
    exe = Path(argv[0])
    game_args = argv[argv.index("--") + 1 :]
    with tempfile.TemporaryDirectory(prefix="osc-load-flow-") as tmp:
        user_dir = Path(tmp)
        save = user_dir / "savegames" / "Player" / "flow.oscsave"
        game = subprocess.run(
            [
                str(exe),
                *game_args,
                "--user-dir",
                str(user_dir),
                "--save",
                str(save),
                "--save-at",
                str(SAVE_AT),
            ],
            capture_output=True,
            text=True,
            timeout=TIMEOUT_SECONDS,
            check=False,
        )
        if game.returncode == SKIPPED:
            print("no game data: skipped")
            return SKIPPED
        if game.returncode != 0 or not save.exists():
            print(f"the game run failed or saved nothing: exit {game.returncode}")
            return 1

        if by_replay:
            return check_by_replay(exe, user_dir, save, SAVE_AT)

        if run_flow(exe, user_dir, must_say="restored at tick") != 0:
            return 1

        # The fallback: a damaged snapshot, each load catching up instead,
        # through a history with a post-load in it (the save made in a
        # loaded game)
        again = save.with_name("again.oscsave")
        if not again.exists():
            print("the flow saved no again.oscsave")
            return 1
        damaged_dir = Path(tmp) / "damaged"
        damaged = damaged_dir / "savegames" / "Player" / "flow.oscsave"
        damaged.parent.mkdir(parents=True)
        key = (user_dir / KEY_FILE).read_bytes()
        _ = (damaged_dir / KEY_FILE).write_bytes(key)
        _ = damaged.write_bytes(damage_snapshot(again.read_bytes(), key))
        if run_flow(exe, damaged_dir, must_say="not restored") != 0:
            return 1
        return check_performance(exe, user_dir, save, SAVE_AT)


def check_by_replay(exe: Path, user_dir: Path, save: Path, saved_tick: int) -> int:
    """Each of the game's loads, given --load-by-replay, catches up."""
    caught_up = f"catching up to beat {saved_tick} (--load-by-replay)"
    flow = run_flow(
        exe, user_dir, must_say=caught_up, never_say="restored at tick", extra=[LOAD_BY_REPLAY]
    )
    if flow != 0:
        return 1
    # The --load the game opens (offscreen, unpaced), as the Load dialog does
    game = subprocess.run(
        [
            str(exe),
            "--user-dir",
            str(user_dir),
            "--load",
            str(save),
            LOAD_BY_REPLAY,
            "--fast-match",
            str(saved_tick + 60),
        ],
        capture_output=True,
        text=True,
        timeout=TIMEOUT_SECONDS,
        check=False,
    )
    if game.returncode != 0 or caught_up not in game.stdout or "restored at tick" in game.stdout:
        code = game.returncode
        print(f"FAIL: --load {LOAD_BY_REPLAY}: didn't catch up from the history, exit {code}")
        print((game.stdout + game.stderr)[-2000:])
        return 1
    print(f"PASS: --load {LOAD_BY_REPLAY}: the game's load caught up to beat {saved_tick}")
    return 0


def check_performance(exe: Path, user_dir: Path, save: Path, saved_tick: int) -> int:
    """Loaded games count only ticks played in each performance interval."""
    for mode, flags in (("threaded", []), ("serial", ["--no-sim-thread"])):
        telemetry = user_dir / f"loaded-perf-{mode}.jsonl"
        game = subprocess.run(
            [
                str(exe),
                "--user-dir",
                str(user_dir),
                "--load",
                str(save),
                "--fast-match",
                str(saved_tick + 250),
                "--match-telemetry",
                str(telemetry),
                *flags,
            ],
            capture_output=True,
            text=True,
            timeout=TIMEOUT_SECONDS,
            check=False,
        )
        if game.returncode != 0 or f"restored at tick {saved_tick} " not in game.stdout:
            print(f"FAIL: loaded perf {mode}: save did not restore, exit {game.returncode}")
            print((game.stdout + game.stderr)[-2000:])
            return 1
        previous = saved_tick
        samples = 0
        for line in telemetry.read_text().splitlines():
            # MatchTelemetry writes a JSON object per line; validate the fields below.
            record = cast(dict[str, object], json.loads(line))
            if record.get("record") != "perf":
                continue
            tick, ticks = record.get("tick"), record.get("ticks")
            if not isinstance(tick, int) or ticks != tick - previous:
                print(f"FAIL: loaded perf {mode}: {record}, interval began at {previous}")
                return 1
            previous = tick
            samples += 1
        if samples < 2:
            print(f"FAIL: loaded perf {mode}: only {samples} performance samples")
            return 1
        print(f"PASS: loaded perf {mode}: {samples} intervals count only their advancing ticks")
    return 0


KEY_FILE = "opensupcom-snapshot.key"


def snapshot_hash(b: bytes) -> int:
    """src/sim/sim_snapshot.cpp's snapshot_hash."""
    mask = (1 << 64) - 1
    h = 0xCBF29CE484222325
    i = 0
    while i + 8 <= len(b):
        h = ((h ^ int.from_bytes(b[i : i + 8], "little")) * 0x9E3779B97F4A7C15) & mask
        h ^= h >> 32
        i += 8
    for c in b[i:]:
        h = ((h ^ c) * 0x100000001B3) & mask
    return h


def damage_snapshot(save: bytes, key: bytes) -> bytes:
    """The save with a byte of its snapshot's Lua heap flipped, the
    snapshot's own hash and its signature made good again
    (SavedGame::serialize's layout: the signature, then the binary that took
    the snapshot, which the signature covers before the snapshot)."""
    pos = 7 + 4  # magic, version
    for _ in range(2):  # build, name
        pos += 4 + int.from_bytes(save[pos : pos + 4], "little")
    pos += 4  # beat
    labels = int.from_bytes(save[pos : pos + 4], "little")
    pos += 4
    for _ in range(labels):  # the selection sets: a unit, then a name
        pos += 8
        pos += 4 + int.from_bytes(save[pos : pos + 4], "little")
    raw_size = int.from_bytes(save[pos : pos + 8], "little")
    packed_size = int.from_bytes(save[pos + 8 : pos + 16], "little")
    pos += 16
    snap = bytearray(zlib.decompress(save[pos : pos + packed_size]))
    assert len(snap) == raw_size
    snap[len(snap) - 64] ^= 0x40  # in the Lua heap, which comes last
    snap[-8:] = snapshot_hash(bytes(snap[:-8])).to_bytes(8, "little")
    packed = zlib.compress(bytes(snap), 1)
    binary_at = pos + packed_size + 32  # past the old signature
    binary = save[binary_at : binary_at + 32]
    mac = hmac.new(key, binary + bytes(snap), hashlib.sha256).digest()
    head = bytearray(save[: pos - 16])
    head += len(snap).to_bytes(8, "little") + len(packed).to_bytes(8, "little")
    return bytes(head) + packed + mac + save[pos + packed_size + len(mac) :]


def run_flow(
    exe: Path,
    user_dir: Path,
    must_say: str = "",
    never_say: str = "",
    extra: list[str] | None = None,
) -> int:
    flow = subprocess.run(
        [str(exe), "--user-dir", str(user_dir), "--load-flow-test", *(extra or [])],
        capture_output=True,
        text=True,
        timeout=TIMEOUT_SECONDS,
        check=False,
    )
    for line in flow.stdout.splitlines():
        if "load-flow" in line or line.startswith("LOAD") or "not restored" in line:
            print(line)
    if flow.returncode == 0 and must_say and must_say not in flow.stdout:
        print(f"the flow never said '{must_say}'")
        return 1
    if flow.returncode == 0 and never_say and never_say in flow.stdout:
        print(f"the flow said '{never_say}'")
        return 1
    return flow.returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
