"""Run in the test VM with lsv loaded: sudo python3 test/vdev.py."""

import errno
import mmap
import os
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
THIRD = "/dev/ram2"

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


def direct_io(path, size, *, writing=False):
    """Issue one aligned I/O so the test can check the exact errno from the kernel."""
    mode = os.O_WRONLY if writing else os.O_RDONLY
    fd = os.open(path, mode | os.O_DIRECT)
    try:
        with mmap.mmap(-1, size) as buf:
            if writing:
                return os.write(fd, buf)
            return os.readv(fd, [buf])
    finally:
        os.close(fd)


def map_member(table, name=DM_NAME):
    """Switch a disk between normal operation and failure while the array is online."""
    ctl.run(["dmsetup", "reload", name, "--table", table])
    ctl.run(["dmsetup", "resume", name])
    ctl.run(["udevadm", "settle"])


@dataclass(frozen=True)
class ArraySpec(ctl.DeviceSpec):
    """Add the array layout and RAID0 chunk size to lsvtest settings."""

    layout: str = "linear"
    chunk_size: int = 2 * CELL

    def attrs(self):
        attrs = super().attrs()
        attrs["layout"] = self.layout
        if self.layout == "raid0":
            attrs["chunk_size"] = self.chunk_size
        return attrs


class VdevTests(unittest.TestCase):
    def setUp(self):
        if not ctl.module_loaded():
            self.fail("Load lsv first")
        if Path("/sys/module/brd").exists():
            self.fail("brd is already loaded; refusing to reuse existing RAM disks")

        # Only remove resources created by this test, in reverse order.
        size_kib = (META + 13 * CELL) // 1024
        ctl.run(["modprobe", "--first-time", "brd", "rd_nr=3", f"rd_size={size_kib}"])
        self.addCleanup(ctl.run, ["modprobe", "-r", "brd"])
        ctl.run(["udevadm", "settle"])
        ctl.run(["dmsetup", "create", DM_NAME, "--table", HEALTHY])
        self.addCleanup(ctl.run, ["dmsetup", "remove", "--retry", DM_NAME])

    def create(self, layout, members=f"{FIRST} {SECOND}", chunk_size=2 * CELL):
        spec = ArraySpec("lsvcheck", members, "bt", cell_size=CELL,
                         layout=layout, chunk_size=chunk_size)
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

    def test_invalid_geometry(self):
        for layout, members, chunk in [
            ("linear", f"{FIRST} {FIRST}", 0),  # duplicate member
            ("raid1", FIRST, 0),
            ("raid0", FIRST, 2 * CELL),
            ("raid0", f"{FIRST} {SECOND}", 0),
            ("raid0", f"{FIRST} {SECOND}", CELL + 512),  # not a whole number of cells
        ]:
            with self.subTest(layout=layout, members=members, chunk=chunk):
                with self.assertRaises(ctl.LsvError) as error:
                    self.create(layout, members, chunk)
                self.assertIsInstance(error.exception.__cause__, OSError)
                self.assertEqual(error.exception.__cause__.errno, errno.EINVAL)

    def test_linear(self):
        self.check_layout("linear", "ABCDEFGHIJKLMNOPQRSTUV", "ABCDEFGHI", "JKLMNOPQRSTUV")

    def test_linear_partial_cell(self):
        # Half a cell after the ninth cell must not shift the start of disk B.
        sectors = SECTORS + CELL // 2 // 512
        map_member(f"0 {sectors} linear /dev/ram0 0")
        self.check_layout("linear", "ABCDEFGHIJKLMNOPQRSTUV", "ABCDEFGHI", "JKLMNOPQRSTUV")
        self.check_data("/dev/ram0", "\0", META // CELL + 9)

    def test_raid0(self):
        # Four full chunks per member. The ninth cell on the smaller disk is unused.
        self.check_layout("raid0", "ABCDEFGHIJKLMNOP", "ABEFIJMN", "CDGHKLOP")
        self.check_data("/dev/ram0", "\0", META // CELL + 8)

    def test_raid0_three_members(self):
        # Two complete stripes: after EF on the third disk, GH wraps to the first.
        dev = self.create("raid0", f"{FIRST} {SECOND} {THIRD}")
        write(dev, "ABCDEFGHIJKL")
        self.check_data(dev, "ABCDEFGHIJKL")
        self.check_data("/dev/ram0", "ABGH", META // CELL)
        self.check_data(SECOND, "CDIJ", META // CELL)
        self.check_data(THIRD, "EFKL", META // CELL)

    def test_raid0_overwrite(self):
        dev = self.create("raid0")
        write(dev, "AB")
        # Overwriting LBA 0 allocates PBA 2 on the second disk, freeing PBA 0.
        write(dev, "C", start=0)
        self.check_data(dev, "CB")
        # The next write reuses PBA 0 on the first disk.
        write(dev, "D", start=2)
        self.check_data(dev, "CBD")
        self.check_data("/dev/ram0", "DB", META // CELL)
        self.check_data(SECOND, "C", META // CELL)

    def test_raid0_split_read_error(self):
        dev = self.create("raid0")
        write(dev, "ABCD")
        self.assertEqual(direct_io(dev, 4 * CELL), 4 * CELL)
        map_member(FAILED)
        # AB fail but CD still succeed. The whole 16 KiB read must report EIO.
        self.check_data(dev, "CD", start=2)
        with self.assertRaises(OSError) as error:
            direct_io(dev, 4 * CELL)
        self.assertEqual(error.exception.errno, errno.EIO)

    def test_raid1(self):
        self.check_layout("raid1", "ABCDEFGHI", "ABCDEFGHI", "ABCDEFGHI")

    def test_raid1_read_retry(self):
        dev = self.create("raid1")
        write(dev, "A")
        # Change only the second disk's copy to B. Reading A first and B after
        # the first disk fails shows that RAID1 retries the read on the second disk.
        write(SECOND, "B", start=META // CELL)
        self.check_data(dev, "A")
        map_member(FAILED)
        self.check_data(dev, "B")
        map_member(HEALTHY)
        self.check_data(dev, "A")

    def test_raid1_missed_write(self):
        dev = self.create("raid1")
        write(dev, "A")
        map_member(FAILED)
        write(dev, "B", start=1)
        map_member(HEALTHY)
        # The first disk is reachable again but still lacks B.
        self.check_data(dev, "AB")
        write(dev, "C", start=2)
        self.check_data(dev, "ABC")
        self.check_data("/dev/ram0", "A\0\0", META // CELL)
        self.check_data(SECOND, "ABC", META // CELL)

    def map_second(self):
        """Give the second mirror a switchable mapping for read failures."""
        name = "lsv-test-second"
        table = f"0 {SECTORS} linear {SECOND} 0"
        ctl.run(["dmsetup", "create", name, "--table", table])
        self.addCleanup(ctl.run, ["dmsetup", "remove", "--retry", name])
        return name

    def test_raid1_retry_twice(self):
        name = self.map_second()
        dev = self.create("raid1", f"{FIRST} /dev/mapper/{name} {THIRD}")
        write(dev, "A")
        # Only the third mirror can serve this read.
        map_member(FAILED)
        map_member(FAILED, name)
        self.check_data(dev, "A")

    def test_raid1_no_good_mirror(self):
        name = self.map_second()
        dev = self.create("raid1", f"{FIRST} /dev/mapper/{name}")
        write(dev, "A")
        self.check_data(dev, "A")
        map_member(FAILED)
        map_member(FAILED, name)
        with self.assertRaises(OSError) as error:
            direct_io(dev, CELL)
        self.assertEqual(error.exception.errno, errno.EIO)
        with self.assertRaises(OSError) as error:
            direct_io(dev, CELL, writing=True)
        self.assertEqual(error.exception.errno, errno.EIO)


if __name__ == "__main__":
    unittest.main(verbosity=2)
