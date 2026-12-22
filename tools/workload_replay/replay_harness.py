#!/usr/bin/env python3
"""Replay a recorded workload through TemperedLB and check the resulting placement."""

import argparse
import json
import re
import shlex
import statistics
import subprocess
import sys
import tempfile
from collections import defaultdict
from dataclasses import asdict, dataclass
from pathlib import Path

# Matches the replay debug print of an ElementIDStruct: (id,home,curr,migratable)
PLACEMENT = re.compile(r"^vt: \[(\d+)\].*element \((\d+),.*\) is here on phase \d+ after LB")
RANK_DONE = re.compile(r"^vt: \[(\d+)\].*Number of objects after LB:")
ANSI_COLOR = re.compile(r"\x1b\[[0-9;]*m")

# Gives each rank its own log, since launchers may splice lines from different ranks
RANK_LOG_WRAPPER = 'exec "$@" > "$0/$(uname -n).$$.log" 2>&1'

DEFAULT_TOLERANCE = {"imbalance": 0.05, "max_work_relative": 0.05}


class ReplayError(Exception):
    """A problem that cannot be loaded, or a replay that gave no usable placement."""


@dataclass(frozen=True)
class Task:
    recorded_rank: int
    migratable: bool
    load: float
    footprint: float
    working: float
    shared_id: int | None


@dataclass(frozen=True)
class SharedBlock:
    size: float
    home: int


@dataclass(frozen=True)
class Problem:
    tasks: dict[int, Task]
    blocks: dict[int, SharedBlock]
    rank_working: list[float]

    def recorded_placement(self):
        return {task_id: task.recorded_rank for task_id, task in self.tasks.items()}


@dataclass(frozen=True)
class Score:
    max_memory: float
    imbalance: float
    max_work: float


def load_settings(path):
    settings = json.loads(path.read_text())
    weights = settings["weights"]
    if weights["beta"] or weights["gamma"]:
        raise ReplayError("beta and gamma must be 0 until replay migrates communication data (#2549)")
    if settings["repeats"] < 1:
        raise ReplayError("repeats must be at least 1")
    return settings


def rank_files(settings_path, settings):
    pattern = settings["data_file"]
    folder = settings_path.parent
    files = [folder / pattern.replace("%p", str(rank)) for rank in range(settings["ranks"])]
    missing = [file.name for file in files if not file.is_file()]
    found = len(list(folder.glob(pattern.replace("%p", "[0-9]*"))))
    if missing or found != len(files):
        raise ReplayError(f"expected {len(files)} rank files matching {pattern}, found {found}")
    return files


def load_problem(files, phase):
    tasks, blocks, rank_working = {}, {}, []
    for rank, file in enumerate(files):
        phases = {entry["id"]: entry for entry in json.loads(file.read_text())["phases"]}
        if phase not in phases:
            raise ReplayError(f"{file.name} has no phase {phase}")
        working_here = 0.0
        for entry in phases[phase]["tasks"]:
            entity, user = entry["entity"], entry.get("user_defined", {})
            if "id" not in entity:
                raise ReplayError(f"{file.name} has a task without an 'id'")
            if entity["id"] in tasks:
                raise ReplayError(f"task {entity['id']} is recorded more than once")
            shared_id = user.get("shared_id")
            tasks[entity["id"]] = Task(
                recorded_rank=rank,
                migratable=entity["migratable"],
                load=entry["time"],
                footprint=user.get("task_footprint_bytes", 0.0),
                working=user.get("task_working_bytes", 0.0),
                shared_id=shared_id,
            )
            working_here = max(working_here, user.get("rank_working_bytes", 0.0))
            if shared_id is not None:
                block = SharedBlock(user.get("shared_bytes", 0.0), int(user.get("home_rank", rank)))
                if blocks.setdefault(shared_id, block) != block:
                    raise ReplayError(f"shared block {shared_id} has conflicting sizes or homes")
        rank_working.append(working_here)
    return Problem(tasks, blocks, rank_working)


def score_placement(problem, placement, weights):
    tasks_on = defaultdict(list)
    for task_id, rank in placement.items():
        tasks_on[rank].append(problem.tasks[task_id])

    loads, memory, work = [], [], []
    for rank, rank_working in enumerate(problem.rank_working):
        tasks = tasks_on[rank]
        blocks = [problem.blocks[i] for i in {t.shared_id for t in tasks} - {None}]
        load = sum(t.load for t in tasks)
        off_home = sum(b.size for b in blocks if b.home != rank)
        loads.append(load)
        memory.append(
            rank_working
            + sum(b.size for b in blocks)
            + sum(t.footprint for t in tasks)
            + max((t.working for t in tasks), default=0.0)
        )
        work.append(weights["alpha"] * load + weights["delta"] * off_home)

    average = statistics.mean(loads)
    imbalance = max(loads) / average - 1 if average else 0.0
    return Score(max(memory), imbalance, max(work))


def replay_command(args, settings_path, settings, log_dir):
    lb_args = [settings["lb_args"]]
    lb_args += [f"{name}={value}" for name, value in settings["weights"].items()]
    if settings.get("memory_threshold"):
        lb_args.append(f"memory_threshold={settings['memory_threshold']}")
    return [
        *shlex.split(args.launcher), "-n", str(settings["ranks"]),
        "sh", "-c", RANK_LOG_WRAPPER, str(log_dir),
        str(args.simulate_replay.resolve()), str(settings["phase"]), "1",
        "--vt_lb", "--vt_lb_name=TemperedLB", "--vt_lb_run_lb_first_phase",
        f"--vt_lb_args={' '.join(lb_args)}",
        f"--vt_lb_data_dir_in={settings_path.parent.resolve()}",
        f"--vt_lb_data_file_in={settings['data_file']}",
        "--vt_lb_data_in", "--vt_debug_replay", "--vt_debug_level=normal", "--vt_no_color",
    ]


def run_replay(command, log_dir, timeout):
    process = subprocess.Popen(
        command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    )
    try:
        launcher_output, _ = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        # Terminate rather than kill, so the launcher can stop its ranks
        process.terminate()
        process.communicate()
        raise ReplayError(f"timed out after {timeout} s") from None

    logs = [ANSI_COLOR.sub("", log.read_text()) for log in sorted(log_dir.glob("*.log"))]
    if process.returncode != 0:
        lines = "\n".join([launcher_output, *logs]).splitlines()
        # Routine replay prints would bury the error
        tail = "\n".join([line for line in lines if " replay: " not in line][-30:])
        raise ReplayError(f"exited with code {process.returncode}\n{tail}")
    return logs


def parse_placement(logs, problem):
    lines = [line for log in logs for line in log.splitlines()]
    finished = sorted(int(m[1]) for m in map(RANK_DONE.match, lines) if m)
    if not finished:
        raise ReplayError("no placement was printed; vt must be built with vt_debug_verbose=1")
    if finished != list(range(len(problem.rank_working))):
        raise ReplayError(f"expected one job with every rank finishing once, got ranks {finished}")

    # Replay only prints migratable tasks, and the others stay where they were recorded
    placement = {i: t.recorded_rank for i, t in problem.tasks.items() if not t.migratable}
    for match in filter(None, map(PLACEMENT.match, lines)):
        rank, task_id = int(match[1]), int(match[2])
        if task_id not in problem.tasks:
            raise ReplayError(f"unknown task {task_id} was placed on rank {rank}")
        if task_id in placement:
            raise ReplayError(f"task {task_id} was placed more than once")
        placement[task_id] = rank

    unplaced = problem.tasks.keys() - placement.keys()
    if unplaced:
        raise ReplayError(f"{len(unplaced)} tasks were not placed on any rank")
    return placement


def check_run(score, before, memory_threshold):
    failures = []
    if memory_threshold and score.max_memory > memory_threshold:
        failures.append(f"memory {score.max_memory:.4g} exceeds the limit {memory_threshold:.4g}")
    if score.max_work > before.max_work * (1 + 1e-9):
        failures.append(f"W_max rose from {before.max_work:.4g} to {score.max_work:.4g}")
    return failures


def check_expected(median, expected, tolerance):
    limits = {
        "imbalance": expected["imbalance"] + tolerance["imbalance"],
        "max_work": expected["max_work"] * (1 + tolerance["max_work_relative"]),
    }
    return [
        f"median {name} {median[name]:.4g} is worse than the saved {expected[name]:.4g}"
        for name, limit in limits.items()
        if median[name] > limit
    ]


def run_repeats(args, settings, problem, before):
    scores, failures = [], []
    for repeat in range(1, settings["repeats"] + 1):
        with tempfile.TemporaryDirectory(prefix="vt-replay-") as log_dir:
            command = replay_command(args, args.settings, settings, log_dir)
            try:
                logs = run_replay(command, Path(log_dir), args.timeout)
                placement = parse_placement(logs, problem)
            except ReplayError as error:
                failures.append(f"run {repeat}: {error}")
                continue
        score = score_placement(problem, placement, settings["weights"])
        scores.append(score)
        run_failures = check_run(score, before, settings.get("memory_threshold"))
        failures += [f"run {repeat}: {failure}" for failure in run_failures]
    return scores, failures


def print_report(name, before, scores, median):
    print(f"{name}: {len(scores)} completed runs")
    print(f"{'':12}{'before':>12}{'median':>12}{'min':>12}{'max':>12}")
    for field, start in asdict(before).items():
        values = [getattr(score, field) for score in scores]
        columns = [start, median[field], min(values), max(values)] if values else [start]
        print(f"{field:12}" + "".join(f"{value:12.4g}" for value in columns))


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("settings", type=Path, help="replay settings file, next to its rank files")
    parser.add_argument("--simulate-replay", type=Path, required=True, help="simulate_replay program")
    parser.add_argument("--launcher", default="mpirun", help="MPI launcher and its extra flags")
    parser.add_argument("--timeout", type=float, default=60, help="seconds allowed per run")
    parser.add_argument("--output", type=Path, help="write the full results to this JSON file")
    parser.add_argument(
        "--update-expected", action="store_true", help="save the medians as the accepted results"
    )
    return parser.parse_args()


def main():
    args = parse_args()
    try:
        settings = load_settings(args.settings)
        problem = load_problem(rank_files(args.settings, settings), settings["phase"])
    except ReplayError as error:
        sys.exit(f"FAIL: {error}")

    before = score_placement(problem, problem.recorded_placement(), settings["weights"])
    scores, failures = run_repeats(args, settings, problem, before)
    median = {
        field: statistics.median(getattr(score, field) for score in scores)
        for field in asdict(before)
    } if scores else {}
    print_report(args.settings.stem, before, scores, median)

    expected_path = args.settings.with_suffix(".expected.json")
    if args.update_expected and not failures:
        expected_path.write_text(json.dumps(median, indent=2) + "\n")
        print(f"Saved {expected_path}")
    elif expected_path.is_file() and median:
        tolerance = DEFAULT_TOLERANCE | settings.get("tolerance", {})
        failures += check_expected(median, json.loads(expected_path.read_text()), tolerance)
    elif not expected_path.is_file():
        print("No saved results, so I and W_max were not compared")

    if args.output:
        results = {
            "settings": settings,
            "before": asdict(before),
            "runs": [asdict(score) for score in scores],
            "median": median,
            "failures": failures,
        }
        args.output.write_text(json.dumps(results, indent=2) + "\n")

    for failure in failures:
        print(f"FAIL: {failure}")
    print("FAILED" if failures else "PASSED")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
