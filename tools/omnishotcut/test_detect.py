"""No models, subprocesses or media files required."""
from io import BytesIO
import unittest
import detect


class WindowsTest(unittest.TestCase):
    def test_streaming_and_tail_padding(self):
        stream = BytesIO(bytes(range(30)))
        windows = detect.read_windows(stream, 3, 4)
        self.assertEqual(next(windows), (bytes(range(12)), 0))
        self.assertEqual(stream.tell(), 12)
        self.assertEqual(list(windows), [(bytes(range(12, 24)), 0), (bytes(range(24, 30)) + bytes(6), 2)])

    def test_exact_and_truncated(self):
        self.assertEqual(list(detect.read_windows(BytesIO(bytes(6)), 3, 2)), [(bytes(6), 0)])
        self.assertEqual(list(detect.read_windows(BytesIO(), 3, 2)), [])
        with self.assertRaises(ValueError):
            list(detect.read_windows(BytesIO(bytes(5)), 3, 2))

    def test_trim_is_half_open_and_path_stays_one_argument(self):
        path = "clip 音 & 100%.mp4"
        command = detect.decode_command("ffmpeg", path, 320, 180, 7, 93)
        self.assertEqual(command[command.index("-i") + 1], path)
        self.assertEqual(command[command.index("-vf") + 1], "trim=start_frame=7:end_frame=93")


if __name__ == "__main__":
    unittest.main()
