"""PlatformIO build step: puts the name of the time server into the app.

pool.ntp.org, unless KUMI_SNTP_SERVER names another one. An empty or invalid value stops
the build, because a board without a time server would stay offline.
"""
import os
import re

DEFAULT = "pool.ntp.org"
LABEL = r"[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?"


def flags(environ):
    name = environ.get("KUMI_SNTP_SERVER", DEFAULT)
    if len(name) > 253 or not re.fullmatch(rf"{LABEL}(?:\.{LABEL})*", name):
        raise SystemExit("KUMI_SNTP_SERVER must be a host name. Unset it to use the default.")
    return [f'-DKUMI_SNTP_SERVER=\\"{name}\\"', f"-DKUMI_SNTP_DEFAULT={int(name == DEFAULT)}"]


if "Import" in globals():  # started by PlatformIO, not by a test
    Import("env")  # noqa: F821
    env.Append(SRC_BUILD_FLAGS=flags(os.environ))  # noqa: F821
