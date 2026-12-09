from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from demo_panel import Mirror, clean, node_of, read_login, read_settings, summarise


class DemoPanelTests(unittest.TestCase):
    def test_settings_and_login_files(self):
        settings = read_settings("# private\nDOMAIN=lab.example\n\nCLOUD_DOCKER=sudo -n docker\nHASH=a=b\n")
        self.assertEqual(settings, {"DOMAIN": "lab.example", "CLOUD_DOCKER": "sudo -n docker", "HASH": "a=b"})
        self.assertEqual(read_login("user: team\npassword: p:w=1\n"), ("team", "p:w=1"))
        with self.assertRaises(ValueError):
            read_login("user: team\n")

    def test_mirror_reads_its_host_and_docker_prefix_from_settings(self):
        mirror = Mirror({"DOMAIN": "lab.example"}, ("team", "secret"))
        self.assertEqual((mirror.url, mirror.ssh_host, mirror.docker), ("https://lab.example/", None, "docker"))
        mirror = Mirror({"DOMAIN": "lab.example", "CLOUD_SSH": "vm", "CLOUD_DOCKER": "sudo -n docker"}, ("t", "s"))
        self.assertEqual((mirror.ssh_host, mirror.docker), ("vm", "sudo -n docker"))

    def test_console_lines_are_cleaned_and_name_their_node(self):
        line = clean(b"\x1b[1;32muart:~$ \x1b[mCOMMIT index=909 term=42 event=EVENT_N2 replayed=0\r")
        self.assertEqual(line, "COMMIT index=909 term=42 event=EVENT_N2 replayed=0")
        self.assertIsNone(node_of(line))
        self.assertEqual(node_of("NETWORK node=3 term=42 leader=3 commit=908 nodes=0x6 links=0x3c cockpit_ok=0"), 3)

    def test_summary_of_a_current_mirror_after_a_pi_outage(self):
        # N1 back with only bus A up; N2 and N3 fully up.
        state = {
            "stale": False,
            "heartbeat": {"time_master": 3, "raft": {"leader": 3, "term": 42, "nodes": 7, "links": 0b111101}},
            "entries": [{"index": "913"}, {"index": "914"}],
            "last_replay": {"events": 3, "entries": 6, "first": 906, "last": 911, "truncated": False},
        }
        self.assertEqual(summarise(state), {
            "banner": "CURRENT",
            "leader": "Leader N3 · time master N3 · term 42 · newest entry 914",
            "nodes": "N1: alive, A up, B down   N2: alive, A up, B up   N3: alive, A up, B up",
            "replay": "Held during the last Pi outage: 3 event(s) in entries 906–911",
        })

    def test_summary_of_a_stale_mirror_that_never_heard_the_pi(self):
        summary = summarise({"stale": True, "heartbeat": {}, "entries": [], "last_replay": None})
        self.assertEqual(summary["banner"], "STALE")
        self.assertEqual(summary["leader"], "Leader N? · time master N? · term ? · newest entry none")
        self.assertEqual(summary["nodes"], "N1: unknown   N2: unknown   N3: unknown")
        self.assertEqual(summary["replay"], "No replayed entries among those shown")


if __name__ == "__main__":
    unittest.main()
