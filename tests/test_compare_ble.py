import unittest

from scripts.compare_ble import Comparison


class ProbeTests(unittest.TestCase):
    def setUp(self):
        self.c = Comparison(0.5)
        self.a = "FRAME esp32 " + "a"*24 + " -65"
        self.b = self.a.replace("esp32", "esp32s3")

    def test_equal_payload_from_both_ports(self):
        self.c.feed("esp32", self.a, 1)
        self.c.feed("esp32", self.a, 1.1)
        self.assertEqual(self.c.counts["pairs"], 0)
        self.assertIn("gap_ms=100", self.c.feed("esp32s3", self.b, 1.2))
        self.assertEqual(self.c.counts["pairs"], 1)

    def test_late_or_different_frames(self):
        self.c.feed("esp32", self.a, 0)
        self.c.feed("esp32s3", self.b, 1)
        self.c.feed("esp32", self.a.replace("a", "b"), 1.1)
        self.assertEqual(self.c.counts["pairs"], 0)

    def test_wrong_target(self):
        with self.assertRaises(ValueError):
            self.c.feed("esp32s3", self.a, 0)

    def test_health_and_drops(self):
        for t in ("esp32", "esp32s3"):
            self.c.feed(t, f"HEALTH {t} 1 100 0", 1)
        self.assertTrue(self.c.healthy(2))
        self.assertFalse(self.c.healthy(15))
        self.c.feed("esp32", "HEALTH esp32 1 101 1", 3)
        self.assertFalse(self.c.healthy(4))
