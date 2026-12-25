"""Tells a hung test process from one that a busy computer runs slowly.

A limit on wall time cannot: with every core taken by other programs, scenarios that need 100 s ran into a limit of 300 s
and failed a release (2026-12-25). What a process has worked does not depend on what else runs.
"""

from typing import Optional

# Longer than the wait limit inside the tests (tests/hang_limit.h), so a test that waits in vain still says for what.
STALL_SECONDS = 330.0
# Less than this in a whole stall period is a process that waits. A starved one gets far more, and the hook's periodic
# threads far less.
STALL_CPU_SECONDS = 1.0


class HangJudge:
    """Judges one process by its processor time: it hangs when it stops working, and loops when it works too much."""

    def __init__(self, cpu_limit: float, stall_seconds: float = STALL_SECONDS,
                 stall_cpu: float = STALL_CPU_SECONDS) -> None:
        self._cpu_limit = cpu_limit
        self._stall_seconds = stall_seconds
        self._stall_cpu = stall_cpu
        self._period_start: Optional[float] = None
        self._period_cpu = 0.0

    def verdict(self, now: float, cpu_seconds: float) -> Optional[str]:
        """Why the process has to be ended, None while it is making progress. `now` is any steady clock in seconds."""
        if cpu_seconds > self._cpu_limit:
            return f"still running after {cpu_seconds:.0f} s of processor time (limit {self._cpu_limit:.0f} s)"
        if self._period_start is None or cpu_seconds - self._period_cpu >= self._stall_cpu:
            self._period_start, self._period_cpu = now, cpu_seconds
        elif now - self._period_start >= self._stall_seconds:
            return (f"hung: {cpu_seconds - self._period_cpu:.2f} s of processor time in the last "
                    f"{now - self._period_start:.0f} s")
        return None
