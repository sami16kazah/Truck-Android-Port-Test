"""Which game binaries are recompiled and where they live in guest memory.

DLLs all prefer 0x10000000, so each gets its own slot; the runtime loader
applies the same relocations when it maps the user's files.
Paths are relative to the game install directory.
"""

MODULES = [
    # name            path                      guest base
    ("prism3d.exe",   "prism3d.exe",            0x00400000),
    ("p3shared.dll",  "p3shared.dll",           0x10000000),
    ("game.dll",      "game/sys/game.dll",      0x10100000),
    ("vorbis.dll",    "vorbis.dll",             0x10200000),
    ("ogg.dll",       "ogg.dll",                0x10300000),
    ("vorbisfile.dll", "vorbisfile.dll",        0x10310000),
    ("gl.dll",        "sys/gl.dll",             0x10320000),
    ("ds8.dll",       "sys/ds8.dll",            0x10340000),
    ("input.dll",     "sys/input.dll",          0x10360000),
    ("loaders.dll",   "sys/loaders.dll",        0x10380000),
    ("pmd.dll",       "sys/pmd.dll",            0x10390000),
    ("psm.dll",       "sys/psm.dll",            0x103A0000),
    ("client.dll",    "sys/client.dll",         0x103B0000),
    ("dx8.dll",       "sys/dx8.dll",            0x103C0000),
]

# Imports that never return: code after a call to them is not followed.
NORETURN_IMPORTS = {
    ("kernel32.dll", "ExitProcess"), ("kernel32.dll", "TerminateProcess"),
    ("kernel32.dll", "RaiseException"), ("kernel32.dll", "ExitThread"),
    ("msvcrt.dll", "exit"), ("msvcrt.dll", "_exit"), ("msvcrt.dll", "abort"),
    ("msvcrt.dll", "_CxxThrowException"), ("msvcrt.dll", "?terminate@@YAXXZ"),
}

# Extra function entry points found by runtime "missing function" reports.
EXTRA_ENTRIES = set()
