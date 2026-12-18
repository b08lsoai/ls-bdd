"""Run in the test VM with lsv loaded: sudo python3 test/vdev.py."""

import subprocess
import unittest
from dataclasses import dataclass
from pathlib import Path

from lsvtest import ctl

CELL = 4096
META = 16 * 1024
DM_NAME = "lsv-test-first"
FIRST = f"/dev/mapper/{DM_NAME}"
SECOND = "/dev/ram1"

# Device Mapper counts 512-byte sectors. Limit the first disk to metadata
# plus 9 data cells, leaving all 13 data cells available on the second disk.
SECTORS = (META + 9 * CELL) // 512
# Forward the entire range to /dev/ram0 starting at sector 0.
HEALTHY = f"0 {SECTORS} linear /dev/ram0 0"
# Return an I/O error for every request in the same range.
FAILED = f"0 {SECTORS} error"


def cells(labels):
    """Each letter fills one cell, e.g. 'AB' is 4 KiB of A followed by 4 KiB of B."""
    return b"".join(bytes([letter]) * CELL for letter in labels.encode())


def write(path, labels, start=0):
    # Serial writes to a fresh linear lmap allocate PBA 0, 1, 2, ...
    subprocess.run(
        ["dd", f"of={path}", f"bs={CELL}", f"seek={start}", "iflag=fullblock",
         "oflag=direct", "conv=notrunc", "status=none"],
        input=cells(labels), check=True,
    )


def read(path, count, start=0):
    return subprocess.check_output([
        "dd", f"if={path}", f"bs={CELL}", f"skip={start}", f"count={count}",
        "iflag=direct", "status=none",
    ])


def map_first(table):
    """Switch the first disk between normal operation and failure while the array is online."""
    ctl.run(["dmsetup", "reload", DM_NAME, "--table", table])
    ctl.run(["dmsetup", "resume", DM_NAME])
    ctl.run(["udevadm", "settle"])


@dataclass(frozen=True)
class ArraySpec(ctl.DeviceSpec):
    """Extend lsvtest's device settings with a choice of layout and a two-cell RAID0 chunk."""

    layout: str = "linear"

    def attrs(self):
        attrs = super().attrs()
        attrs["layout"] = self.layout
        if self.layout == "raid0":
            attrs["chunk_size"] = 2 * CELL
        return attrs


class VdevTests(unittest.TestCase):
    def setUp(self):
        if not ctl.module_loaded():
            self.fail("Load lsv first")
        if Path("/sys/module/brd").exists():
            self.fail("brd is already loaded; refusing to reuse existing RAM disks")

        # Only remove resources created by this test, in reverse order.
        size_kib = (META + 13 * CELL) // 1024
        ctl.run(["modprobe", "--first-time", "brd", "rd_nr=2", f"rd_size={size_kib}"])
        self.addCleanup(ctl.run, ["modprobe", "-r", "brd"])
        ctl.run(["udevadm", "settle"])
        ctl.run(["dmsetup", "create", DM_NAME, "--table", HEALTHY])
        self.addCleanup(ctl.run, ["dmsetup", "remove", "--retry", DM_NAME])

    def create(self, layout):
        spec = ArraySpec("lsvcheck", f"{FIRST} {SECOND}", "bt", cell_size=CELL, layout=layout)
        dev = ctl.Device(spec)
        dev.create(timeout=0)
        self.addCleanup(dev.destroy)
        dev.wait_node(5)
        return dev.path

    def check_data(self, path, labels, start=0):
        data = read(path, len(labels), start)
        self.assertEqual(len(data), len(labels) * CELL, f"short read on {path}")
        for i, label in enumerate(labels):
            block = data[i * CELL:(i + 1) * CELL]
            if block != cells(label):
                self.fail(f"{path}, cell {start+i}: expected {label}, got {block[:8]!r}...")

    def check_layout(self, layout, data, first, second):
        """Check array capacity, read back the data and verify its placement on both disks."""
        dev = self.create(layout)
        size = int(ctl.run(["blockdev", "--getsize64", str(dev)]).stdout)
        self.assertEqual(size, len(data) * CELL)
        write(dev, data)
        self.check_data(dev, data)
        # Inspect the underlying disks directly, skipping each metadata area.
        self.check_data("/dev/ram0", first, META // CELL)
        self.check_data(SECOND, second, META // CELL)

    def test_linear(self):
        self.check_layout("linear", "ABCDEFGHIJKLMNOPQRSTUV", "ABCDEFGHI", "JKLMNOPQRSTUV")

    def test_raid0(self):
        # Four full chunks per member. The ninth cell on the smaller disk is unused.
        self.check_layout("raid0", "ABCDEFGHIJKLMNOP", "ABEFIJMN", "CDGHKLOP")
        self.check_data("/dev/ram0", "\0", META // CELL + 8)

    def test_raid1(self):
        self.check_layout("raid1", "ABCDEFGHI", "ABCDEFGHI", "ABCDEFGHI")

    def test_raid1_read_retry(self):
        dev = self.create("raid1")
        write(dev, "A")
        # Change only the second disk's copy to B. Reading A first and B after
        # the first disk fails shows that RAID1 retries the read on the second disk.
        write(SECOND, "B", start=META // CELL)
        self.check_data(dev, "A")
        map_first(FAILED)
        self.check_data(dev, "B")
        map_first(HEALTHY)
        self.check_data(dev, "A")

    def test_raid1_missed_write(self):
        dev = self.create("raid1")
        write(dev, "A")
        map_first(FAILED)
        write(dev, "B", start=1)
        map_first(HEALTHY)
        # The first disk is reachable again but still lacks B.
        self.check_data(dev, "AB")
        write(dev, "C", start=2)
        self.check_data(dev, "ABC")
        self.check_data("/dev/ram0", "A\0\0", META // CELL)
        self.check_data(SECOND, "ABC", META // CELL)


if __name__ == "__main__":
    unittest.main(verbosity=2)
