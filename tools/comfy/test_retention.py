"""Exercise the node's cleanup handlers without a ComfyUI install or live server."""
import importlib.util
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch


def isolated_node(output):
    mocked = {name: MagicMock() for name in (
        "aiohttp", "torch", "numpy", "cv2", "comfy", "comfy.clip_vision",
        "comfy.model_management", "folder_paths", "nodes", "server")}
    mocked["folder_paths"].get_output_directory.return_value = output
    spec = importlib.util.spec_from_file_location("isolated_node", Path(__file__).with_name("roundtable_batch.py"))
    node = importlib.util.module_from_spec(spec)
    with patch.dict(sys.modules, mocked):
        spec.loader.exec_module(node)
    return node


class RetentionTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.output = Path(directory.name)
        self.node = isolated_node(self.output)
        self.keys = ["a" * 32 + "_0", "b" * 32 + "_1"]
        for key in self.keys:
            path = self.node.job_dir(key)
            path.mkdir(parents=True)
            (path / "frames.pt").write_bytes(b"frames")
            (path / "stash_abc_0.pt").write_bytes(b"latent")
            (path / "notes.txt").write_bytes(b"not ours")

    def test_keep_and_legacy_sweeps_leave_both_clients_untouched(self):
        a, b = self.keys
        self.assertTrue(self.node.mark_keep(a))
        self.assertEqual(self.node.sweep("c" * 32), [])
        self.assertFalse(self.node.release_files(a))
        self.assertTrue(self.node.release_files(b))
        self.assertTrue((self.node.job_dir(a) / "frames.pt").exists())
        self.assertTrue((self.node.job_dir(a) / "stash_abc_0.pt").exists())
        self.assertEqual([p.name for p in self.node.job_dir(b).iterdir()], ["notes.txt"])
        with self.assertRaises(ValueError):
            self.node.release_files("../outside")

    def test_only_named_checkpoint_files_are_removed(self):
        key = self.keys[0]
        cache = self.output / "gap_scail2_cache" / ("rt_batch_" + key)
        cache.mkdir(parents=True)
        for name in ["chunk_1.pt", "chunk_x.pt", "manifest.json", "other.pt"]:
            (cache / name).touch()
        self.assertTrue(self.node.release_files(key))
        self.assertEqual({p.name for p in cache.iterdir()}, {"chunk_x.pt", "other.pt"})

    def test_failed_staging_does_not_overwrite_shared_cache(self):
        path = self.node.job_dir(self.keys[1]) / "frames.pt"
        node = self.node
        node.torch.save.side_effect = OSError("write failed")
        with patch.object(node, "cpu", return_value=None), patch.object(node, "tensor_bytes", return_value=0), \
                patch.object(node.shutil, "disk_usage", return_value=MagicMock(free=10**11)):
            with self.assertRaises(OSError):
                node.save(path, None)
        self.assertEqual(path.read_bytes(), b"frames")
        self.assertFalse(list(path.parent.glob("*.partial")))


if __name__ == "__main__":
    unittest.main()
