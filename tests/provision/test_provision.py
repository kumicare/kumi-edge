"""Host tests for the settings installer. Synthetic values, no device, no real port."""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import pty
import re
import select
import subprocess
import sys
import tempfile
import termios
import time
import tty
import unittest
from unittest import mock

import serial

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "provision" / "provision.py"
EXAMPLE = TOOL.with_name("board-config.example.env")
COMPONENTS = ROOT / "firmware" / "components"
CXX = os.environ.get("CXX", "clang++")

spec = importlib.util.spec_from_file_location("provision", TOOL)
provision = importlib.util.module_from_spec(spec)
spec.loader.exec_module(provision)


def pem(label, size=0):
    """Built from parts, so that secret scanners do not see a key in this file."""
    head, tail = f"-----BEGIN {label}-----\n".encode(), f"\n-----END {label}-----\n".encode()
    return head + b"x" * max(1, size - len(head) - len(tail)) + tail


CA, CERT, KEY = pem("CERTIFICATE"), pem("CERTIFICATE") + b"\n", pem("PRIVATE" + " KEY")
BINDKEY = bytes(range(0x30, 0x40))


def settings():
    values = {
        "MODE": b"lab_network", "HOME_ID": b"synthetic-home", "DEVICE_ID": b"synthetic-door",
        "WIFI_SSID": b"synthetic ssid", "WIFI_PASSWORD": b"synthetic#wifi=pass",
        "MQTT_HOST": b"broker.synthetic.test", "MQTT_PORT": b"8883",
        "SENSOR_BINDKEY": BINDKEY.hex().encode(), "TRUST_SOURCE": b"ca_pem",
        "CA_PEM_FILE": b"synthetic-ca.pem",
    }
    for board, target in (("A", b"esp32"), ("B", b"esp32s3")):
        name = board.lower().encode()
        values |= {f"BOARD_{board}_{key}": value for key, value in {
            "TARGET": target, "BOARD_ID": b"synthetic-board-" + name,
            "GATEWAY_ID": b"synthetic-gateway-" + name,
            "MQTT_CLIENT_ID": b"synthetic-client-" + name,
            "MQTT_USERNAME": b"synthetic-user-" + name,
            "MQTT_PASSWORD": b"synthetic-mqtt-" + name}.items()}
    return values


class FakePort:
    """Gives scripted chunks, one per read. An exception in the script is raised."""

    def __init__(self, *before, after=()):
        self.script, self.after, self.written, self.now = list(before), list(after), b"", 0.0
        self.flushed = 0

    def read(self, _size):
        self.now += 0.2
        item = self.script.pop(0) if self.script else b""
        if isinstance(item, BaseException):
            raise item
        return item

    def write(self, data):
        self.written += data
        self.script = self.script + self.after

    def reset_input_buffer(self):
        self.flushed += 1


class ProvisionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.app = Path(temp.name) / "board_app"
        subprocess.run(
            [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic", "-g",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             f"-I{ROOT / 'tests' / 'settings'}", f"-I{COMPONENTS / 'settings' / 'include'}",
             f"-I{COMPONENTS / 'device' / 'include'}",
             str(Path(__file__).with_name("board_app.cpp")),
             str(COMPONENTS / "settings" / "settings.cpp"),
             str(COMPONENTS / "device" / "device.cpp"), "-o", str(cls.app)],
            check=True, timeout=180)

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name).resolve()
        self.config = self.dir / "board.env"
        self.values = settings()
        self.files = {"synthetic-ca.pem": CA}

    # Helpers

    def write(self, path, data, mode=0o600):
        path.write_bytes(data)
        path.chmod(mode)

    def write_all(self):
        for name, data in self.files.items():
            self.write(self.dir / name, data)
        self.write(self.config, b"".join(
            key.encode() + b"=" + value + b"\n" for key, value in self.values.items()))

    def assert_no_values(self, text):
        for key, value in self.values.items():
            if not key.endswith(("TARGET", "MODE", "TRUST_SOURCE")) and len(value) >= 4:
                self.assertNotIn(value.strip(b"\"'").decode("latin-1"), text, key)
        self.assertNotIn("Traceback", text)
        self.assertNotIn("xxx", text)  # body of the PEM files

    def tool(self, *args, answer="A", write=True):
        """Runs the command in this process. Returns exit code and all output."""
        if write:
            self.write_all()
        out = io.StringIO()
        stdin = mock.Mock()
        stdin.isatty.return_value = True
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out), \
                mock.patch.object(sys, "stdin", stdin), \
                mock.patch("builtins.input", side_effect=[answer]):
            try:
                code = provision.main(["--config", str(self.config), *args])
            except SystemExit as stop:
                code = stop.code
        self.assert_no_values(out.getvalue())
        return code, out.getvalue()

    def dry(self, board="A", **kwargs):
        with mock.patch.object(provision, "open_port", side_effect=AssertionError):
            return self.tool("--board", board, "--dry-run", **kwargs)

    def assert_refused(self, *lines, board="A", **kwargs):
        code, out = self.dry(board, **kwargs)
        self.assertEqual(code, 1, out)
        self.assertEqual(sorted(out.splitlines()), sorted(f"error: {line}" for line in lines))

    def image(self, board="A"):
        self.write_all()
        config = provision.parse_config(self.config.read_bytes())
        return provision.encode(provision.board_values(config, board, self.dir))

    def decode(self, image, target="esp32"):
        done = subprocess.run([str(self.app), "decode", target], input=image, capture_output=True,
                              timeout=20, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
        self.assertEqual(done.stderr, b"")
        status, *rest = done.stdout.decode().splitlines()
        return status, {name: bytes.fromhex(value) for name, value in
                        (line.split("=") for line in rest)}

    def install(self, port, target=b"esp32"):
        """Returns None or the Problem."""
        try:
            provision.install(port, self.IMAGE, target, clock=lambda: port.now)
        except provision.Problem as problem:
            return problem
        return None

    # Bytes against the real parser, save and load

    def expected(self, board):
        fields = {}
        for field in provision.FIELDS:
            key = provision.key_for(field)
            value = self.values.get(f"BOARD_{board}_{key}", self.values.get(key, b""))
            fields[field] = self.files[value.decode()] if key.endswith("_FILE") and value else value
        fields["sensor_bindkey"] = bytes.fromhex(fields["sensor_bindkey"].decode())
        return fields

    def test_firmware_loads_the_same_values(self):
        for board, target in (("A", "esp32"), ("B", "esp32s3")):
            self.assertEqual(self.decode(self.image(board), target),
                             ("profile=ok store=ok", self.expected(board)))

    def test_firmware_loads_every_field_at_its_maximum_length(self):
        for field in ("board_id", "gateway_id", "mqtt_client_id", "home_id", "device_id",
                      "mqtt_host", "wifi_password", "mqtt_username", "mqtt_password"):
            self.set_field(field, b"m" * provision.FIELDS[field])
        self.set_field("wifi_ssid", b"\xc3\xa9" * 16)
        self.files = {"ca": pem("CERTIFICATE", 2048), "cert": pem("CERTIFICATE", 2048),
                      "key": pem("PRIVATE" + " KEY", 2048)}
        self.values |= {"CA_PEM_FILE": b"ca", "BOARD_A_CLIENT_CERT_PEM_FILE": b"cert",
                        "BOARD_A_CLIENT_KEY_PEM_FILE": b"key"}
        image = self.image()
        self.assertEqual(len(image), 6894)  # kMaxImageLen
        self.assertEqual(self.decode(image), ("profile=ok store=ok", self.expected("A")))

    def test_firmware_accepts_the_certificate_bundle(self):
        self.values["TRUST_SOURCE"] = b"certificate_bundle"
        del self.values["CA_PEM_FILE"]
        self.assertEqual(self.decode(self.image()), ("profile=ok store=ok", self.expected("A")))

    def test_firmware_refuses_the_image_of_the_other_target(self):
        self.assertEqual(self.decode(self.image("B"), "esp32"),
                         ("profile=invalid store=ok invalid=target", {}))

    def test_words_match_the_firmware(self):
        source = (COMPONENTS / "settings" / "settings.cpp").read_text()

        def names(kind):
            body = re.search(r"to_string\(%s value\) \{(.*?)\n\}" % kind, source, re.S)[1]
            return [name for name in re.findall(r'return "(\w+)"', body) if name != "unknown"]

        self.assertEqual(list(provision.FIELDS), names("Field"))
        self.assertEqual(list(provision.PROFILE_WORDS), names("ProfileStatus"))
        self.assertEqual(list(provision.STORE_WORDS), names("StoreStatus"))

    # Fields

    def set_field(self, field, value, board="A"):
        key = provision.key_for(field)
        self.values[key if key in self.values else f"BOARD_{board}_{key}"] = value

    def test_every_missing_field_is_named(self):
        for field in provision.FIELDS:
            if field in ("client_cert_pem", "client_key_pem"):
                continue
            with self.subTest(field=field):
                self.values = settings()
                self.set_field(field, b"")
                self.assert_refused(f"{field}: missing")

    def test_all_problems_are_reported_together(self):
        self.set_field("wifi_ssid", b"")
        self.set_field("mqtt_port", b"1883")
        self.set_field("mqtt_password", b"")
        self.assert_refused("wifi_ssid: missing", "mqtt_port: invalid", "mqtt_password: missing")

    def test_invalid_fields(self):
        cases = [(field, b"m" * (limit + 1)) for field, limit in provision.FIELDS.items()
                 if limit > 2 and field not in (*provision.PEM_FIELDS, "sensor_bindkey")]
        cases += [(field, b"bad/value") for field in provision.ID_FIELDS]
        cases += [
            ("target", b"esp32c3"), ("mode", b"production"), ("mqtt_port", b"08883"),
            ("mqtt_host", b"mqtts://host"), ("wifi_password", b"nul\0nul"),
            ("trust_source", b"none"),
            ("sensor_bindkey", b"00" * 16), ("sensor_bindkey", b"ab" * 15),
            ("sensor_bindkey", b"zz" * 16),
        ]
        for field, value in cases:
            with self.subTest(field=field, size=len(value)):
                self.values = settings()
                self.set_field(field, value)
                self.assert_refused(f"{field}: invalid")

    def test_certificate_fields(self):
        self.values |= {"BOARD_A_CLIENT_CERT_PEM_FILE": b"synthetic-cert.pem",
                        "BOARD_A_CLIENT_KEY_PEM_FILE": b"synthetic-key.pem"}
        self.files |= {"synthetic-cert.pem": CERT, "synthetic-key.pem": KEY}
        self.assertEqual(self.dry()[0], 0)

        encrypted = pem("ENCRYPTED " + "PRIVATE" + " KEY")
        for name, field, data, reason in (
            ("synthetic-ca.pem", "ca_pem", KEY, "invalid"),
            ("synthetic-ca.pem", "ca_pem", CA + KEY, "invalid"),
            ("synthetic-ca.pem", "ca_pem", b"\n" + CA, "invalid"),
            ("synthetic-ca.pem", "ca_pem", CA[:-30], "invalid"),
            ("synthetic-ca.pem", "ca_pem", pem("CERTIFICATE", 2049), "file is too long"),
            ("synthetic-cert.pem", "client_cert_pem", KEY, "invalid"),
            ("synthetic-key.pem", "client_key_pem", CERT, "invalid"),
            ("synthetic-key.pem", "client_key_pem", encrypted, "invalid"),
        ):
            with self.subTest(field=field, reason=reason), \
                    mock.patch.dict(self.files, {name: data}):
                self.assert_refused(f"{field}: {reason}")

        del self.values["BOARD_A_CLIENT_KEY_PEM_FILE"]
        self.assert_refused("client_key_pem: missing")
        self.values["BOARD_A_CLIENT_CERT_PEM_FILE"] = b""
        self.values["TRUST_SOURCE"] = b"certificate_bundle"
        self.assert_refused("ca_pem: not allowed with this trust_source")

    def test_both_boards_must_differ(self):
        for field in ("board_id", "gateway_id", "mqtt_client_id"):
            key = provision.key_for(field)
            for board, other in (("A", "B"), ("B", "A")):
                with self.subTest(field=field, board=board):
                    self.values = settings()
                    self.values[f"BOARD_{board}_{key}"] = self.values[f"BOARD_{other}_{key}"]
                    self.assert_refused(f"{field}: the same for both boards", board=board)
            del self.values[f"BOARD_A_{key}"], self.values[f"BOARD_B_{key}"]
            self.values[key] = b"synthetic-shared"
            self.assert_refused(f"{field}: the same for both boards")
            self.values = settings()
            del self.values[f"BOARD_B_{key}"]
            self.assert_refused(f"{field}: missing for board B, so it cannot be compared")

    # Settings file

    def test_lines_are_taken_literally(self):
        self.values["WIFI_SSID"] = b'"  $HOME \\n #1 "'
        self.values["WIFI_PASSWORD"] = b"'it's\"quoted'"
        _, fields = self.decode(self.image())
        self.assertEqual(fields["wifi_ssid"], b"  $HOME \\n #1 ")
        self.assertEqual(fields["wifi_password"], b"it's\"quoted")

    def test_bad_lines_are_named_by_number_only(self):
        def refused(line, reason):
            with self.subTest(line=line):
                self.write_all()
                with self.config.open("ab") as file:
                    file.write(b"# comment\n\n" + line + b"\n")
                number = len(self.values) + 3
                self.assert_refused(f"settings file: line {number}: {reason}", write=False)

        del self.values["HOME_ID"]
        for line in (b"stray-secret-line", b"stray-secret=1", b"export HOME_ID=x", b"\xff=1"):
            refused(line, "not a known KEY=value line")
        refused(b"MODE=capture_only", "MODE is already set")
        for value in (b" x", b"x ", b"x\r", b"x # note"):
            refused(b"HOME_ID=" + value, "HOME_ID has outer spaces or a comment; use quotes")
        for value in (b'"x', b"'x\"", b'"', b'"x" # note'):
            refused(b"HOME_ID=" + value, "HOME_ID has no closing quote at the end of the line")

    def test_shared_and_own_value_conflict(self):
        self.values["BOARD_B_HOME_ID"] = b"synthetic-other"
        self.assert_refused("settings file: HOME_ID is set for both boards and again for one board")

    def test_files_must_be_private(self):
        self.write_all()
        reason = "group or others have access to the file; use chmod 600"
        for path, prefix in ((self.config, "settings file"),
                             (self.dir / "synthetic-ca.pem", "ca_pem")):
            for mode in (0o640, 0o604, 0o620, 0o610):
                with self.subTest(file=prefix, mode=oct(mode)):
                    path.chmod(mode)
                    self.assert_refused(f"{prefix}: {reason}", write=False)
            path.chmod(0o600)
            with self.subTest(file=prefix), mock.patch.object(
                    provision.os, "geteuid", return_value=os.geteuid() + 1):
                self.assertIn(f"error: {prefix if prefix == 'settings file' else 'settings file'}: "
                              "file belongs to another user", self.dry(write=False)[1])
            path.unlink()
            self.assert_refused(f"{prefix}: file cannot be opened", write=False)
            os.mkfifo(path, 0o600)
            self.assert_refused(f"{prefix}: not a regular file", write=False)
            path.unlink()
            self.write_all()
        self.write(self.config, b"#" * (provision.CONFIG_MAX + 1))
        self.assert_refused("settings file: file is too long", write=False)

    def git(self, *args):
        env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        subprocess.run(["git", "-C", str(self.dir), *args], check=True, capture_output=True,
                       timeout=30, env=env)

    def test_files_must_not_be_tracked(self):
        self.write_all()
        self.git("init")
        self.assertEqual(self.dry(write=False)[0], 0)
        for path, prefix in ((self.config, "settings file"),
                             (self.dir / "synthetic-ca.pem", "ca_pem")):
            self.git("add", "-f", path.name)
            self.assert_refused(f"{prefix}: file is tracked by Git", write=False)
            # A link outside the repository or a misleading environment does not hide it.
            with tempfile.TemporaryDirectory() as other:
                link = Path(other) / "link"
                link.symlink_to(self.config)
                with mock.patch.object(self, "config", link), \
                        mock.patch.dict(os.environ, {"GIT_DIR": other}):
                    self.assert_refused(f"{prefix}: file is tracked by Git", write=False)
            self.git("rm", "--cached", path.name)

        reason = "settings file: Git could not tell whether the file is tracked"
        with mock.patch.dict(os.environ, {"PATH": "/nonexistent"}):
            self.assert_refused(reason, write=False)
        self.write(self.dir / ".git" / "index", b"broken index")
        self.assert_refused(reason, write=False)

    def test_files_changed_during_the_check_are_refused(self):
        self.write_all()
        repo = self.dir / "repo"
        repo.mkdir()
        self.write(repo / "board.env", b"MODE=capture_only\n")
        subprocess.run(["git", "-C", str(repo), "init"], check=True, capture_output=True)
        subprocess.run(["git", "-C", str(repo), "add", "-f", "board.env"], check=True)
        private = self.dir / "private"
        private.mkdir()
        target = private / "board.env"
        real_open = os.open

        def link():
            target.unlink()
            target.symlink_to(repo / "board.env")

        def replace():
            self.write(self.dir / "new", b"MODE=lab_network\n")
            os.replace(self.dir / "new", target)

        def link_parent():
            private.rename(self.dir / "moved")
            private.symlink_to(self.dir / "moved")

        def untrack():
            subprocess.run(["git", "-C", str(repo), "rm", "--cached", "board.env"], check=True,
                           capture_output=True)

        def refused(path, reason, before=None, after=None):
            def swapping_open(name, *args, **kwargs):
                if Path(name) != path:
                    return real_open(name, *args, **kwargs)
                if before:
                    before()
                fd = real_open(name, *args, **kwargs)
                if after:
                    after()
                return fd

            with mock.patch.object(provision.os, "open", swapping_open), \
                    self.assertRaises(provision.Problem) as caught:
                provision.read_private(path, 100)
            self.assertEqual(caught.exception.lines, (reason,))

        self.write(target, b"MODE=capture_only\n")
        refused(target, "file cannot be opened", before=link)
        target.unlink()
        self.write(target, b"MODE=capture_only\n")
        refused(target, "file was replaced during the check", after=replace)
        refused(target, "file was replaced during the check", before=link_parent)
        refused(repo / "board.env", "file is tracked by Git", after=untrack)
        private.unlink()
        private.mkdir()
        self.write(target, b"MODE=capture_only\n")
        # Tracked only after the first check.
        subprocess.run(["git", "-C", str(private), "init"], check=True, capture_output=True)
        refused(target, "file is tracked by Git", after=lambda: subprocess.run(
            ["git", "-C", str(private), "add", "-f", "board.env"], check=True))

    def test_example_lists_every_key_and_cannot_be_installed(self):
        text = EXAMPLE.read_bytes()
        config = provision.parse_config(text)
        used = {re.sub("^BOARD_[AB]_", "", key) for key in config}
        # BOARD_ID exists only per board, so the prefix is never cut from it.
        self.assertEqual(used, {provision.key_for(field) for field in provision.FIELDS})
        self.values = {}
        self.write(self.config, text)
        self.write(self.dir / "fake-ca.pem", CA)
        for board in ("A", "B"):
            self.assert_refused("sensor_bindkey: invalid", board=board, write=False)

    # Command

    def test_dry_run_names_fields_and_opens_nothing(self):
        code, out = self.dry()
        self.assertEqual((code, out.splitlines()), (0, [
            "Fields ok: board_id, gateway_id, home_id, device_id, target, mode, wifi_ssid, "
            "wifi_password, mqtt_host, mqtt_port, mqtt_client_id, mqtt_username, mqtt_password, "
            "trust_source, ca_pem, sensor_bindkey",
            "Board A, target esp32, mode lab_network",
            "Dry run: no port was opened and nothing was sent."]))

    def test_wrong_arguments_are_not_repeated(self):
        for args in (["--board", "misplaced"], ["--board", "A", "misplaced"], ["--board", "A"],
                     ["--board", "A", "--port", "socket://misplaced"]):
            code, out = self.tool(*args)
            self.assertEqual(code, 2)
            self.assertNotIn("misplaced", out)

    def test_nothing_is_opened_without_confirmation(self):
        with mock.patch.object(provision, "open_port") as opened:
            for answer in ("", "B", "yes", EOFError(), KeyboardInterrupt()):
                code, out = self.tool("--board", "A", "--port", "/dev/none", answer=answer)
                self.assertEqual(code, 1)
                self.assertIn("Board A, target esp32, mode lab_network\n", out)
                self.assertIn("error: not confirmed\nerror: nothing was sent\n", out)
            done = subprocess.run(
                [sys.executable, str(TOOL), "--config", str(self.config), "--board", "A",
                 "--port", "/dev/none"], input=b"A\n", capture_output=True, timeout=30)
            self.assertEqual(done.returncode, 1)
            self.assertIn(b"confirmation needs a terminal", done.stderr)
        opened.assert_not_called()

    def test_unexpected_errors_do_not_show_their_text(self):
        secret = self.values["WIFI_PASSWORD"].decode()
        with mock.patch.object(provision, "encode", side_effect=ValueError(secret)):
            code, out = self.dry()
        self.assertEqual((code, out), (1, "error: internal error (ValueError)\n"))

    def test_port_that_cannot_be_opened(self):
        code, out = self.tool("--board", "A", "--port", "/dev/does-not-exist-44")
        self.assertEqual(code, 1)
        self.assertIn("nothing was sent", out)

    # Exchange with a fake port

    IMAGE = b"\xa5KCF\x01\x00\x02\x0a\x1b\x2c\x3dxx"
    RESULT = b"\r\nkumi-prov result crc=0a1b2c3d "
    READY = b"\r\nkumi-prov ready version=1 target=esp32\r\n"

    def test_sends_once_after_the_announcement(self):
        port = FakePort(b"boot log \xff\xfe\r\n", b"noise" * 300, self.READY[:20], self.READY[20:],
                        after=[self.READY, b"I (1) log\r\n\r\nkumi-prov res",
                               b"ult crc=0a1b2c3d profile=ok store=ok\r\n"])
        self.assertIsNone(self.install(port))
        self.assertEqual((port.written, port.flushed), (self.IMAGE, 1))

    def test_an_older_result_confirms_nothing(self):
        good, other = (b"profile=ok store=ok\r\n",
                       b"\r\nkumi-prov result crc=0a1b2c3e profile=ok store=ok\r\n")
        timeout = ("the board did not answer in time", provision.UNKNOWN)
        for name, port in (
            ("in the read that found ready", FakePort(self.READY + self.RESULT + good)),
            ("from another request, in that read", FakePort(self.READY + other)),
            ("from another request, after the write", FakePort(self.READY, after=[other])),
            ("without a checksum",
             FakePort(self.READY, after=[b"\r\nkumi-prov result " + good])),
        ):
            with self.subTest(name):
                problem = self.install(port)
                self.assertEqual((problem.lines, problem.code), (timeout, 3))
                self.assertEqual(port.written, self.IMAGE)
        # The real answer still counts after a late one.
        self.assertIsNone(self.install(FakePort(self.READY, after=[other, self.RESULT + good])))

    def test_connection_lost_while_clearing_the_input(self):
        port = FakePort(self.READY)
        port.reset_input_buffer = mock.Mock(side_effect=termios.error(6, "synthetic"))
        problem = self.install(port)
        self.assertEqual((problem.lines, problem.code),
                         (("connection lost", "nothing was sent"), 1))
        self.assertEqual(port.written, b"")

    def test_sends_nothing_to_the_wrong_or_a_silent_board(self):
        for script, line in (
            ([], "the board did not announce that it accepts settings"),
            ([b"x" * 600, self.READY.lstrip()],
             "the board did not announce that it accepts settings"),
            ([b"x" * 200] * 200, "the board did not announce that it accepts settings"),
            ([self.READY.replace(b"esp32", b"esp32s3")],
             "this is not the target of the chosen board"),
            ([self.READY.replace(b"=1", b"=2")], "the firmware expects another settings format"),
            ([b"\nkumi-prov ready version=1\n"], "the firmware expects another settings format"),
            ([serial.SerialException("synthetic")], "connection lost"),
            ([KeyboardInterrupt()], "interrupted"),
        ):
            with self.subTest(line=line):
                port = FakePort(*script)
                problem = self.install(port)
                self.assertEqual((problem.lines, problem.code), ((line, "nothing was sent"), 1))
                self.assertEqual(port.written, b"")

    def test_refusals_and_unknown_results(self):
        kept = "the board keeps its old settings"
        for reply, code, lines in (
            (b"refused=outbox_pending", 1, ("the board still holds unsent observations", kept)),
            (b"refused=outbox_unknown", 1,
             ("the board cannot tell whether it holds unsent observations", kept)),
            (b"refused=leaked", 3, ("the board sent an unreadable result", provision.UNKNOWN)),
            (b"profile=invalid store=ok missing=home_id,mode invalid=target", 1,
             ("the board did not accept the settings: profile=invalid store=ok",
              "home_id: missing on the board", "mode: missing on the board",
              "target: invalid for the board", kept)),
            (b"profile=store_failed store=no_space", 3,
             ("the board did not accept the settings: profile=store_failed store=no_space",
              provision.UNKNOWN)),
            (b"profile=ok store=failed", 3,
             ("the board did not accept the settings: profile=ok store=failed", provision.UNKNOWN)),
            (b"profile=ok store=ok leaked-value", 3,
             ("the board sent an unreadable result", provision.UNKNOWN)),
            (b"profile=ok store=ok invalid=leaked", 3,
             ("the board sent an unreadable result", provision.UNKNOWN)),
        ):
            with self.subTest(reply=reply):
                problem = self.install(
                    FakePort(self.READY, after=[self.RESULT + reply + b"\r\n"]))
                self.assertEqual((problem.lines, problem.code), (lines, code))

    def test_a_report_without_checksum_leaves_the_result_open(self):
        problem = self.install(FakePort(self.READY, after=[b"\r\nkumi-prov error leaked\r\n"]))
        self.assertEqual((problem.lines, problem.code),
                         (("the board reports an unreadable request", provision.UNKNOWN), 3))

    def test_lost_connection_and_timeout_after_sending(self):
        for after, line in (
            ([], "the board did not answer in time"),
            ([self.READY] * 200, "the board did not answer in time"),
            ([serial.SerialException("synthetic")], "connection lost"),
            ([OSError(6, "synthetic")], "connection lost"),
            ([KeyboardInterrupt()], "interrupted"),
        ):
            with self.subTest(line=line):
                problem = self.install(FakePort(self.READY, after=after))
                self.assertEqual((problem.lines, problem.code), ((line, provision.UNKNOWN), 3))

        port = FakePort(self.READY)
        port.write = mock.Mock(side_effect=serial.SerialTimeoutException("synthetic"))
        problem = self.install(port)
        self.assertEqual((problem.lines, problem.code), (("connection lost", provision.UNKNOWN), 3))

    # Pseudo-terminal with the real firmware code behind it

    def board(self, *args):
        """Starts the stand-in for the board and returns the device path."""
        master, slave = pty.openpty()
        self.addCleanup(os.close, slave)
        tty.setraw(slave)
        app = subprocess.Popen([str(self.app), "serve", *args], stdin=master, stdout=master,
                               env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
        os.close(master)

        def stop():
            app.kill()
            app.wait()
        self.addCleanup(stop)
        return os.ttyname(slave)

    def test_installs_over_a_pseudo_terminal(self):
        code, out = self.tool("--board", "B", "--port", self.board("esp32s3"), answer="B")
        self.assertEqual((code, out.splitlines()[-1]), (0, "The board stored the settings."), out)

    def test_failures_over_a_pseudo_terminal(self):
        for args, code, line in (
            (["esp32s3"], 1, "error: this is not the target of the chosen board"),
            (["esp32", "refused_save"], 3, "error: the board did not accept the settings: "
                                           "profile=store_failed store=failed"),
            (["esp32", "noise"], 3, "error: the board reports an unreadable request"),
            (["esp32", "lost"], 3, "error: connection lost"),
            (["esp32", "silent"], 3, "error: the board did not answer in time"),
        ):
            with self.subTest(args=args), mock.patch.object(provision, "RESULT_SECONDS", 5):
                result, out = self.tool("--board", "A", "--port", self.board(*args))
                self.assertEqual(result, code, out)
                self.assertIn(line, out.splitlines())

    def test_the_command_itself_asks_and_leaks_nothing(self):
        self.write_all()
        before = sorted(self.dir.iterdir())
        path = self.board("esp32")
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        command = [sys.executable, "-X", "dev", str(TOOL), "--config", str(self.config),
                   "--board", "A", "--port", path]
        process = subprocess.Popen(command, stdin=slave, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT,
                                   env={**os.environ, "TMPDIR": str(self.dir),
                                        "PYTHONDONTWRITEBYTECODE": "1"})
        os.close(slave)
        os.write(master, b"A\n")
        out = process.communicate(timeout=60)[0].decode()
        self.assertEqual(process.returncode, 0, out)
        self.assertIn("Type A to send the settings to this board: ", out)
        self.assert_no_values(out)
        self.assertEqual(sorted(self.dir.iterdir()), before)  # no temporary files

    def test_opening_never_drives_the_reset_line(self):
        """EN is low while RTS is asserted and DTR is not."""
        posix = serial.serialposix
        real = posix.fcntl.ioctl
        path = self.board("esp32")
        for asserted_by_open in (True, False):
            lines = {posix.TIOCM_DTR_str: asserted_by_open, posix.TIOCM_RTS_str: asserted_by_open}
            seen = []

            def ioctl(fd, request, *args):
                if request not in (posix.TIOCMBIS, posix.TIOCMBIC):
                    return real(fd, request, *args)
                lines[args[0]] = request == posix.TIOCMBIS
                seen.append((lines[posix.TIOCM_DTR_str], lines[posix.TIOCM_RTS_str]))
                return 0

            with mock.patch.object(posix.fcntl, "ioctl", ioctl):
                provision.open_port(path).close()
            self.assertNotIn((False, True), seen)
            self.assertEqual(seen[-1], (False, False))


if __name__ == "__main__":
    unittest.main()
