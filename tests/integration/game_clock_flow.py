"""The user side's game time in the game's own frames, offscreen.

CTest: data.game_clock_flow. `--game-clock-flow-test` reads GetGameTimeSeconds
and GameTime every frame: a skirmish launched from the front end runs, is
paused, steps a tick and resumes; its recording (LastGame), watched, is paused
and plays out. Each runs on the sim's thread and, with --no-sim-thread, on the
loop's.

Usage:
    game_clock_flow.py <opensupcom>

Exits 77 (skipped) when the game has no data.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TIMEOUT_SECONDS = 600
SKIPPED = 77


def run(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        args, capture_output=True, text=True, errors="replace", timeout=TIMEOUT_SECONDS, check=False
    )


def show(result: subprocess.CompletedProcess[str], name: str) -> None:
    for line in (result.stdout + result.stderr).splitlines():
        if "game-clock-flow" in line or "FAIL" in line:
            print(f"{name}: {line}")


def main(argv: list[str]) -> int:
    if len(argv) < 1:
        print(__doc__, file=sys.stderr)
        return 2
    exe = argv[0]
    failed: list[str] = []
    with tempfile.TemporaryDirectory(prefix="osc-game-clock-") as tmp:
        recording = Path(tmp) / "clock.oscreplay"
        for threads in ([], ["--no-sim-thread"]):
            name = "skirmish" + (" " + threads[0] if threads else "")
            user = Path(tmp) / f"user{len(threads)}"
            game = run([exe, "--user-dir", str(user), "--game-clock-flow-test", *threads])
            if game.returncode == SKIPPED:
                print("no game data: skipped")
                return SKIPPED
            show(game, name)
            if game.returncode != 0:
                failed.append(f"{name}: exit {game.returncode}")
            last = sorted(user.glob("replays/*/LastGame.oscreplay"))
            if not threads and last:
                _ = shutil.copyfile(last[0], recording)
        if not recording.exists():
            failed.append("skirmish: left no recording")
        else:
            for threads in ([], ["--no-sim-thread"]):
                name = "replay" + (" " + threads[0] if threads else "")
                user = Path(tmp) / "watch"
                watch = run(
                    [exe, "--user-dir", str(user), "--game-clock-flow-test", "--watch"]
                    + [str(recording), *threads]
                )
                show(watch, name)
                if watch.returncode != 0:
                    failed.append(f"{name}: exit {watch.returncode}")
    for line in failed:
        print(f"FAIL {line}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
