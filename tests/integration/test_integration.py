"""Host tests for the integrated app. Synthetic values, no board, radio or network.

The rules of the pipeline itself are tested in tests/pipeline. This covers what the app
adds: the BLE receiver behind the pipeline, new settings over the serial port, the flash
layout and the finished build.
"""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import pty
import re
import select
import struct
import subprocess
import sys
import tempfile
import time
import tty
import unittest
from unittest import mock
import zlib

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "firmware" / "edge_receiver"
TESTS = ROOT / "tests"
CI = ROOT / ".github" / "workflows" / "ci.yml"
# The settings installer. KUMI_PROVISION_TOOL selects another copy.
TOOL = Path(os.environ.get("KUMI_PROVISION_TOOL", ROOT / "tools" / "provision" / "provision.py"))


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


base = load_module("kumi_integration_pipeline", TESTS / "pipeline" / "test_pipeline.py")
check_build = load_module("kumi_check_build", Path(__file__).with_name("check_build.py"))
RECEIVER = base.COMPONENTS / "ble_receiver"
COMMON = [source for source in base.SOURCES if source.name != "pipeline_test.cpp"]
PEM = "-----BEGIN {0}-----\nU1lOVEhFVElDU1lOVEhFVElD\n-----END {0}-----\n"
CA = PEM.format("CERTIFICATE").encode()


def settings(board, mode="lab_network", **changes):
    """Field values in tag order, for the sensor of tests/pipeline."""
    name = {"esp32": b"one", "esp32s3": b"two"}[board]
    values = {
        "board_id": b"board-" + name, "gateway_id": b"gateway-" + name, "home_id": b"home-one",
        "device_id": b"door-one", "target": {"esp32": b"\1", "esp32s3": b"\2"}[board],
        "mode": {"capture_only": b"\1", "lab_network": b"\2"}[mode],
        "wifi_ssid": b"synthetic-ssid", "wifi_password": b"synthetic-wifi-secret",
        "mqtt_host": b"broker.synthetic.test", "mqtt_port": struct.pack(">H", 8883),
        "mqtt_client_id": b"client-" + name, "mqtt_username": b"synthetic-user",
        "mqtt_password": b"synthetic-mqtt-secret", "trust_source": b"\1", "ca_pem": CA,
        "client_cert_pem": b"", "client_key_pem": b"", "sensor_bindkey": base.KEY,
    }
    return values | changes


def image(values):
    payload = b"".join(struct.pack(">BH", tag, len(value)) + value
                       for tag, value in enumerate(values.values(), 1) if value)
    head = struct.pack(">BH", 1, len(payload))
    return b"\xa5KCF" + head + struct.pack(">I", zlib.crc32(head + payload)) + payload


class HostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # The generated frames and the compiler flags of the pipeline tests.
        class Pipeline(base.PipelineHostTests):
            pass
        Pipeline.setUpClass()
        cls.addClassCleanup(Pipeline.doClassCleanups)
        cls.temp = Pipeline.temp
        flags = [*base.FLAGS, *base.FAKES, f"-I{cls.temp}", f"-I{APP / 'src'}"]
        fake_idf = [f"-I{TESTS / 'ble_receiver' / 'fake_idf'}", f"-I{RECEIVER / 'include'}",
                    f"-I{RECEIVER}", str(RECEIVER / "ble_receiver.cpp")]
        jobs = [
            ("plain", ["-O1"], "provisioning_test.cpp"),
            ("sanitized", ["-O1", *base.SANITIZE], "provisioning_test.cpp"),
            ("board_sim", ["-O1", *base.SANITIZE, *fake_idf], "board_sim.cpp"),
        ]
        running = [(name, subprocess.Popen(
            [base.CXX, *flags, *extra, *map(str, COMMON), str(APP / "src" / "provisioning.cpp"),
             str(Path(__file__).with_name(source)), "-o", str(cls.temp / name)]))
            for name, extra, source in jobs]
        failed = [name for name, process in running if process.wait(timeout=300)]
        if failed:
            raise RuntimeError(f"build failed: {failed}")

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name).resolve()

    def test_provisioning(self):
        for name in ("plain", "sanitized"):
            with self.subTest(build=name):
                done = subprocess.run([str(self.temp / name)], capture_output=True, text=True,
                                      timeout=300, env=base.RUN_ENV)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    # Boards. Every call below is one boot of the simulated app.

    def state(self, board):
        folder = self.dir / board
        folder.mkdir(exist_ok=True)
        return folder

    def boot(self, board, *commands):
        """Runs one boot and returns its report."""
        done = subprocess.run([str(self.temp / "board_sim"), str(self.state(board)), board,
                               *commands, "report"], capture_output=True, text=True, timeout=60,
                              env=base.RUN_ENV)
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        report = {"pending": [], "sent": []}
        for line in done.stdout.splitlines():
            word, _, rest = line.partition(" ")
            if word in ("pending", "sent"):
                report[word].append(rest)
            else:
                report[word] = rest
        return report

    def install(self, board, values):
        """Sends settings over the simulated UART. Returns everything the board wrote."""
        app = subprocess.Popen([str(self.temp / "board_sim"), str(self.state(board)), board,
                                "serial"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               env=base.RUN_ENV)
        request, out, sent = image(values), b"", False
        try:
            end = time.monotonic() + 30
            while time.monotonic() < end and b"kumi-prov result" not in out:
                if select.select([app.stdout], [], [], 0.1)[0]:
                    out += os.read(app.stdout.fileno(), 4096)
                if not sent and b"kumi-prov ready version=1 target=%s\r\n" % board.encode() in out:
                    app.stdin.write(request)
                    app.stdin.flush()
                    sent = True
            rest = app.communicate(timeout=30)[0]
        finally:
            app.kill()
            app.wait()
        self.assertTrue(sent, out)
        self.assertEqual(app.returncode, 0)
        self.assertIn(b"\r\nkumi-prov result crc=%s " % request[7:11].hex().encode(), out)
        return out + rest

    def payloads(self, report):
        return [line.split(" ", 1)[1] for line in report["sent"]]

    def test_offline_capture_and_recovery_on_both_boards(self):
        schema = base.contract.observation_validator()
        copies = [f"hear:{i}" for i in range(6) for _ in range(3)]
        records = []
        for board, gateway in (("esp32", "gateway-one"), ("esp32s3", "gateway-two")):
            out = self.install(board, settings(board))
            self.assertIn(b"profile=ok store=ok\r\n", out)

            # Scanning goes on without an access point, and a power cut follows.
            first = self.boot(board, "offline", "run:3000", *copies[:12], "run:60000")
            self.assertEqual((len(first["pending"]), first["sent"]), (4, []))
            self.assertIn("stored=4 repeats=8 ", first["PIPELINE"])
            # Offline again, then the network returns while the board is running.
            second = self.boot(board, "offline", "run:3000", *copies[12:], "run:3000", "online",
                               "run:60000")
            self.assertEqual(second["pending"], [])
            # The same IDs and bytes in the same order, then the new frames.
            self.assertEqual(self.payloads(second)[:4], first["pending"])
            self.assertEqual(len(second["sent"]), 6)
            self.assertEqual(self.boot(board, "run:60000")["sent"], [])
            # With the network from the start, a frame gets the time at which it was heard.
            synced = self.payloads(self.boot(board, "run:10000", "hear:6", "run:10000"))
            self.assertEqual(len(synced), 1)
            heard = json.loads(synced[0])
            self.assertEqual((heard["clockQuality"], heard["monotonicMs"]), ("SYNCED", 11000))
            # The simulated time server says 00:00:01 at 1 s and knows only whole seconds.
            self.assertRegex(heard["observedAt"], r"^2026-01-01T00:00:1[01]\.")

            side = [json.loads(payload) for payload in self.payloads(second)]
            # What the receiver measured. The clock is not known before the network was there.
            self.assertEqual({record["rssi"] for record in side}, {-60})
            self.assertEqual([record["monotonicMs"] for record in side], [4000] * 6)
            self.assertNotIn("SYNCED", [record["clockQuality"] for record in side])
            for report in (first, second):
                self.assertIn(" scanner=scanning ", report["HEARTBEAT"])
            for line, record in zip(second["sent"], side):
                schema.validate(record)
                self.assertEqual(line.split(" ", 1)[0], "care/observation/v1/home/home-one/gateway/"
                                 f"{gateway}/device/door-one")
                self.assertEqual((record["gatewayId"], record["source"]), (gateway, "XIAOMI_BLE"))
            self.assertEqual([record["frameEvidence"]["digest"] for record in side],
                             [hashlib.sha256(base.door_frame(i)).hexdigest() for i in range(6)])
            records += side
        self.assertEqual(len({record["observationId"] for record in records}), 12)
        self.assertEqual(len({record["bootId"] for record in records}), 4)

    def test_capture_only_stays_off_the_network_until_told(self):
        self.install("esp32", settings("esp32", "capture_only"))
        first = self.boot("esp32", "run:3000", "hear:0", "run:3000", "hear:1", "run:60000")
        self.assertEqual(first["network"], "wifi=0 clock=0 mqtt=0")
        self.assertEqual((len(first["pending"]), first["sent"]), (2, []))

        out = self.install("esp32", settings("esp32", mqtt_host=b"other.synthetic.test"))
        self.assertIn(b"refused=outbox_pending\r\n", out)
        self.assertEqual(self.boot("esp32", "run:3000")["pending"], first["pending"])

        out = self.install("esp32", settings("esp32"))
        self.assertIn(b"profile=ok store=ok\r\n", out)
        self.assertEqual(self.payloads(self.boot("esp32", "run:60000")), first["pending"])

    # The real installer

    @unittest.skipUnless(TOOL.exists(), "the settings installer is not in this tree")
    def test_the_installer_and_the_app_agree(self):
        tool = load_module("kumi_integration_provision", TOOL)
        config = self.dir / "board.env"
        (self.dir / "ca.pem").write_bytes(CA)

        def run(**changes):
            lines = {
                "HOME_ID": "home-one", "DEVICE_ID": "door-one", "MODE": "capture_only",
                "WIFI_SSID": "synthetic-ssid", "WIFI_PASSWORD": "synthetic-wifi-secret",
                "MQTT_HOST": "broker.synthetic.test", "MQTT_PORT": "8883",
                "SENSOR_BINDKEY": base.KEY.hex(), "TRUST_SOURCE": "ca_pem", "CA_PEM_FILE": "ca.pem",
            }
            for letter, target, name in (("A", "esp32", "one"), ("B", "esp32s3", "two")):
                lines |= {f"BOARD_{letter}_{key}": value for key, value in {
                    "TARGET": target, "BOARD_ID": f"board-{name}", "GATEWAY_ID": f"gateway-{name}",
                    "MQTT_CLIENT_ID": f"client-{name}", "MQTT_USERNAME": "synthetic-user",
                    "MQTT_PASSWORD": "synthetic-mqtt-secret"}.items()}
            config.write_text("".join(f"{k}={v}\n" for k, v in (lines | changes).items()))
            for path in (config, self.dir / "ca.pem"):
                path.chmod(0o600)
            master, slave = pty.openpty()
            tty.setraw(slave)
            app = subprocess.Popen([str(self.temp / "board_sim"), str(self.state("esp32")),
                                    "esp32", "serial"], stdin=master, stdout=master,
                                   env=base.RUN_ENV)
            out = io.StringIO()
            try:
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out), \
                        mock.patch.object(tool, "confirmed", return_value=True):
                    code = tool.main(["--config", str(config), "--board", "A",
                                      "--port", os.ttyname(slave)])
                if code == 0:
                    app.wait(timeout=30)  # the board restarts by itself
            finally:
                app.kill()
                app.wait()
                # Like the USB adapter, the port outlives a restart of the board.
                os.close(slave)
                os.close(master)
            return code, out.getvalue()

        code, out = run()
        self.assertEqual(code, 0, out)
        report = self.boot("esp32", "run:3000", "hear:0", "run:3000")
        self.assertIn("mode=capture_only capture=running route=ok", report["PIPELINE"])
        code, out = run(HOME_ID="other")
        self.assertEqual(code, 1, out)
        self.assertIn("the board still holds unsent observations", out)
        code, out = run(MODE="lab_network")
        self.assertEqual(code, 0, out)
        self.assertEqual(self.payloads(self.boot("esp32", "run:60000")), report["pending"])


def partition_table(partitions, damage=False):
    data = b"".join(b"\xaa\x50" + struct.pack("<BBII", *entry) + name.encode().ljust(16, b"\0")
                    + bytes(4) for name, entry in partitions.items())
    digest = hashlib.md5(data).digest()
    return (data + b"\xeb\xeb" + b"\xff" * 14 + (bytes(16) if damage else digest)).ljust(
        0xC00, b"\xff")


class LayoutTests(unittest.TestCase):
    def test_partition_file_has_the_agreed_table(self):
        found = {}
        kinds = {"app": 0, "data": 1}
        subtypes = {"nvs": 2, "phy": 1, "factory": 0}
        for line in (APP / "partitions.csv").read_text().splitlines():
            if line.startswith("#"):
                continue
            name, kind, subtype, offset, size, flags = line.split(",")
            unit = {"K": 1 << 10, "M": 1 << 20}.get(size[-1])
            found[name] = (kinds[kind], subtypes[subtype] if subtype in subtypes
                           else int(subtype, 0), int(offset, 0),
                           int(size[:-1]) * unit if unit else int(size, 0))
            self.assertEqual(flags, "")
        self.assertEqual(found, check_build.PARTITIONS)
        end = 0x9000
        for _, _, offset, size in found.values():
            self.assertEqual(offset, end)
            end += size
        self.assertLessEqual(end, 4 << 20)

    def build(self, board="esp32", size=1 << 20, extra=b"", partitions=None,
              time_server=b"\xffBpool.ntp.org\0", **config):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = Path(folder.name)
        chip, code = check_build.BOARDS[board][:2]
        header = bytes([0xE9, 1, 0, code << 4]) + bytes(8) + struct.pack("<H", chip) + bytes(10)
        bundle = b"public roots of www.synthetic.com"
        app = header + bundle + b"-----BEGIN CERTIFICATE-----\0v6.1.1 0.0.0" + time_server + extra
        (path / "firmware.bin").write_bytes(app.ljust(size, b"\0"))
        (path / "bootloader.bin").write_bytes(header.ljust(0x6000, b"\0"))
        (path / "partitions.bin").write_bytes(partitions or partition_table(check_build.PARTITIONS))
        (path / "x509_crt_bundle").write_bytes(bundle)
        (path / "config").mkdir()
        (path / "config" / "sdkconfig.json").write_text(
            json.dumps(check_build.REQUIRED | {"SPIRAM": False} | config))
        return path

    def test_build_check(self):
        for board in ("esp32", "esp32s3"):
            self.assertEqual(check_build.check(board, self.build(board)), ([], [], 1 << 20))
        limit = check_build.APP_MAX
        self.assertEqual(check_build.check("esp32", self.build(size=limit))[:2],
                         ([], ["the app fills 100% of its partition"]))
        self.assertEqual(check_build.check("esp32", self.build(size=int(limit * 0.9) - 1))[:2],
                         ([], []))

        moved = dict(check_build.PARTITIONS, kumi_outbox=(1, 0x40, 0x220000, 0x20000))
        smaller = dict(check_build.PARTITIONS, nvs=(1, 2, 0x9000, 0x5000))
        host = b"broker.synthetic" + b".net"
        for reason, folder in (
            ("does not fit", self.build(size=limit + 1)),
            ("not the agreed one", self.build(partitions=partition_table(moved))),
            ("not the agreed one", self.build(partitions=partition_table(smaller))),
            ("not the agreed one",
             self.build(partitions=partition_table(check_build.PARTITIONS, damage=True))),
            ("not an image for this chip", self.build("esp32s3")),
            ("SPIRAM must be off", self.build(SPIRAM=True)),
            ("SECURE_BOOT must be off", self.build(SECURE_BOOT=True)),
            ("MBEDTLS_HAVE_TIME_DATE must be True", self.build(MBEDTLS_HAVE_TIME_DATE=False)),
            ("LOG_MAXIMUM_LEVEL must be 2", self.build(LOG_MAXIMUM_LEVEL=3)),
            ("a host name", self.build(extra=host + b"\0")),
            ("a host name", self.build(extra=b"x.pool.ntp" + b".org\0")),
            ("a host name", self.build(extra=b"pool.ntp" + b".org.synthetic" + b".net\0")),
            ("default time server exactly once", self.build(time_server=b"\0")),
            ("default time server exactly once", self.build(extra=b"pool.ntp" + b".org\0")),
            ("a URL", self.build(extra=b"mqtts:" + b"//x")),
            ("an IPv4 address", self.build(extra=b"\0" + b"192.0.2" + b".7\0")),
            ("a certificate or key", self.build(extra=CA + b"A" * 16)),
            ("a settings image", self.build(extra=image(settings("esp32")))),
        ):
            with self.subTest(reason=reason):
                problems = check_build.check("esp32", folder)[0]
                self.assertTrue(any(reason in problem for problem in problems), problems)
                with contextlib.redirect_stdout(io.StringIO()) as out:
                    self.assertEqual(check_build.main(["esp32", str(folder)]), 1)
                self.assertNotIn(host.decode(), out.getvalue())

    def test_app_sources(self):
        sources = {path.name: path.read_text() for path in (APP / "src").glob("*.[ch]pp")}
        self.assertEqual(sorted(sources),
                         ["ble_radio.hpp", "main.cpp", "provisioning.cpp", "provisioning.hpp", "safe_start.hpp"])
        text = "\n".join(sources.values())
        # Saved data is never erased, and the network has one switch, inside the pipeline.
        for banned in ("nvs_flash_erase", "nvs_flash_deinit", "nvs_erase", "partition_erase",
                       "ESP_ERROR_CHECK", "ESP_LOG", "std::printf", "esp_wifi", "esp_read_mac"):
            self.assertNotIn(banned, text)
        start = re.search(r"bool start_network\(\) override \{(.*?)\}", text)[1]
        for call in ("net.begin()", "mqtt.begin()"):
            self.assertIn(call, start)
            self.assertEqual(text.count(call), 1)
        self.assertNotIn("KUMI_SNTP_SERVER", CI.read_text())
        # After a crash the serial port comes first, and the boot counter is saved later.
        self.assertRegex(sources["main.cpp"], r"if \(const char \*crash = crash_reason\(reason\)\)\n"
                         r" +hold_after_crash\(crash, sha256, image\);\n +owner\.start\(")

    def test_time_server(self):
        self.assertIn("extra_scripts = pre:time_server.py\n", (APP / "platformio.ini").read_text())
        flags = load_module("kumi_time_server", APP / "time_server.py").flags
        self.assertEqual(flags({}), [r'-DKUMI_SNTP_SERVER=\"pool.ntp.org\"',
                                     "-DKUMI_SNTP_DEFAULT=1"])
        self.assertEqual(flags({"KUMI_SNTP_SERVER": "time.synthetic.test"}),
                         [r'-DKUMI_SNTP_SERVER=\"time.synthetic.test\"', "-DKUMI_SNTP_DEFAULT=0"])
        for bad in ("", " ", "a b", 'a"b', "a..b", "-a", "a/b", "a\n", "$HOME", "a" * 64, "a." * 127 + "a"):
            with self.subTest(name=bad), self.assertRaises(SystemExit):
                flags({"KUMI_SNTP_SERVER": bad})

    def test_ci_requires_the_app(self):
        text = CI.read_text()
        for needed in ('pio run -d firmware/edge_receiver -e "$BOARD"',
                       'check_build.py "$BOARD"', "needs: [apps, build, receiver]",
                       'test "$RECEIVER" = success', "\n  offline:", "\n  ownership:",
                       "\n  firmware:"):
            self.assertIn(needed, text)
        self.assertIn("firmware/ble_probe", (ROOT / "scripts" / "build_ci.sh").read_text())


if __name__ == "__main__":
    unittest.main()
