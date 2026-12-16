#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""Fixtures for the simulator scenarios (tests/sim, doc/simulator.md).

  pytest tests/sim --exe app/build-sim/zephyr/zephyr.exe --log-dir sim-logs

One simulator at a time (the air and NFC UDP ports are fixed), so the
device fixtures are module-scoped and the tests must not run in parallel.
"""

import tempfile
from pathlib import Path

import pytest

from simctl import Sim


def pytest_addoption(parser):
    parser.addoption("--exe", default="app/build-sim/zephyr/zephyr.exe",
                     help="simulator executable (west build -b native_sim/native/64)")
    parser.addoption("--log-dir", default="", help="keep the logs here")


@pytest.fixture(scope="session")
def exe(request):
    path = Path(request.config.getoption("--exe"))
    if not path.exists():
        pytest.exit(f"simulator not built: {path}", returncode=2)
    return path


@pytest.fixture(scope="session")
def log_dir(request):
    d = request.config.getoption("--log-dir")
    return Path(d) if d else Path(tempfile.mkdtemp(prefix="sim_pytest_"))


def _device(exe, log_dir, name, radio_mode, extra=()):
    dev = Sim(exe, log_dir, name).start(radio_mode, extra)
    try:
        yield dev
    finally:
        dev.stop()


@pytest.fixture(scope="module")
def lrw(exe, log_dir, request):
    """A STICKER joined over LoRaWAN (EU868), first telemetry seen."""
    gen = _device(exe, log_dir, request.module.__name__ + "-lrw", "lorawan",
                  ("config interval-report 60",))
    dev = next(gen)
    dev.wait_uplink(port=2, timeout=120, since=0)
    yield dev
    next(gen, None)


@pytest.fixture(scope="module")
def p2p(exe, log_dir, request):
    """A STICKER joined to the simulated P2P hub, first telemetry seen."""
    gen = _device(exe, log_dir, request.module.__name__ + "-p2p", "p2p",
                  ("config interval-report 60",))
    dev = next(gen)
    dev.wait_uplink(port=2, timeout=120, since=0)
    yield dev
    next(gen, None)


@pytest.fixture(scope="module")
def bare(exe, log_dir, request):
    """A factory-fresh STICKER, radio off (shell + NFC only)."""
    gen = _device(exe, log_dir, request.module.__name__ + "-bare", "")
    dev = next(gen)
    yield dev
    next(gen, None)
