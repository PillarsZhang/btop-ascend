"""Run a real btop terminal against an isolated two-card DCMI fixture on Linux."""
import os
import threading
from pathlib import Path
import re
import subprocess
import tempfile

DRIVER = """
int dcmi_init(void) { return 0; }
int dcmi_get_card_num_list(int *n, int *ids, int max) {
    if (max < 2) return -1;
    *n = 2; ids[0] = 0; ids[1] = 1; return 0;
}
int dcmi_get_device_num_in_card(int id, int *n) { *n = 1; return 0; }
int dcmi_get_device_power_info(int id, int chip, int *p) {
    static int counter;
    static int first;
    if (!id) {
        if (++first <= 3 || first == 6) return -1;
        *p = 824;
        return 0;
    }
    *p = 770 + counter++ % 10;
    return 0;
}
int dcmi_get_device_temperature(int id, int chip, int *t) { *t = 52; return 0; }
int dcmi_get_device_utilization_rate(int id, int chip, int type, unsigned *u) {
    if (type == 13) {
        static int reads;
        if (!id && ++reads <= 3) return -1;
        *u = id ? 91 : 0;
        return 0;
    }
    if (type != 2) return -1;
    *u = id ? 33 : 74;
    return 0;
}
struct hbm_info {
    unsigned long long size;
    unsigned int freq;
    unsigned long long used;
    int temp;
    unsigned int bandwidth;
};
int dcmi_get_device_hbm_info(int id, int chip, struct hbm_info *h) {
    h->size = 65536;
    h->used = 16384;
    h->bandwidth = id ? 46 : 101;
    return 0;
}
"""


def main():
    # A preinstalled DCMI library takes priority over the test library.
    if Path("/usr/local/Ascend").exists():
        raise SystemExit("Run in a clean Linux environment without an Ascend installation")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run(["cc", "-shared", "-fPIC", "-x", "c", "-", "-o",
                        str(root / "libdcmi.so")], input=DRIVER.encode(), check=True)
        (root / "btop").mkdir()
        (root / "btop/btop.conf").write_text(
            'shown_gpus = "ascend"\nshown_boxes = "gpu0 gpu1"\nupdate_ms = 500\n'
        )
        env = dict(os.environ, TERM="xterm-256color", XDG_CONFIG_HOME=directory,
                   LD_LIBRARY_PATH=directory, LANG="C.UTF-8")
        # Give btop a terminal of known size and send q after several samples.
        with subprocess.Popen(
            ["script", "-qec", "stty rows 60 cols 160 && exec ./bin/btop", "/dev/null"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env,
        ) as proc:
            def quit_ui():
                if proc.poll() is None:
                    proc.stdin.write(b"q")
                    proc.stdin.flush()
            timer = threading.Timer(5, quit_ui)
            watchdog = threading.Timer(15, proc.kill)
            watchdog.start()
            timer.start()
            try:
                output = proc.stdout.read()
                if proc.wait(timeout=10):
                    raise SystemExit("btop exited with an error")
            finally:
                timer.cancel()
                watchdog.cancel()
        screen = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", " ", output.decode(errors="replace"))
        if "Ascend 0" not in screen or "Ascend 1" not in screen:
            raise SystemExit("Expected two DCMI panels")
        if len(set(re.findall(r"77\.\d\s*W", screen))) < 2:
            raise SystemExit("Second card stopped refreshing after first card failed")
        if not re.search(r"PWR[^W]*N/A.*82\.4\s*W.*PWR[^W]*N/A.*82\.4\s*W", screen, re.S):
            raise SystemExit("Missing power failure or recovery indication")
        for pattern in (r"UTL[^%]*91\s*%\s*AI Core\s*33\s*%",
                        r"UTL[^%]*N/A\s*AI Core\s*74\s*%",
                        r"UTL[^%]*\s0\s*%\s*AI Core\s*74\s*%",
                        r"Bandwidth:[^%]*46\s*%", r"Bandwidth:[^%]*N/A"):
            if not re.search(pattern, screen):
                raise SystemExit(f"Missing independent DCMI reading for {pattern}")
        print("DCMI utilization, HBM bandwidth and failure recovery passed")


if __name__ == "__main__":
    main()
