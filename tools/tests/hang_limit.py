"""The one limit for waiting on something that has to happen, as tests/hang_limit.h is for the C++ tests.

It ends a hang and says nothing about speed: a healthy wait returns at once, and a computer busy with other work can take
many seconds for what usually takes a moment. Never use it for a wait that is meant to expire.
"""

HANG_LIMIT_S = 300
