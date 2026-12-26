import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RMI4_C = ROOT / "drivers" / "board" / "rmi4.c"


class Rmi4LogicTests(unittest.TestCase):
    def test_scale_and_clamp(self):
        src = RMI4_C.read_text(encoding="utf-8")
        self.assertIn("RMI4_I2C_ADDR               0x20u", src)
        self.assertIn("SARGO_QUPV3_SE9_PA          0x00a84000UL", src)
        self.assertIn("SARGO_GCC_WRAP1_S_AHB_CBCR  0x18010u", src)
        self.assertIn("SARGO_GCC_WRAP1_S1_CBCR     0x18144u", src)
        self.assertIn("GENI_SE_FW_REVISION_RO", src)
        self.assertIn("if (fails >= 50)", src)
        self.assertIn("rmi4_release_all(st);", src)

        # Extract rmi4_scale and run it on the host with clang.
        start = src.index("static uint32_t\nrmi4_scale(")
        end = src.index("\n}\n", start) + 3
        func = src[start:end]

        harness = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
{func}
int main(void) {{
    assert(rmi4_scale(0, 1080, false) == 0);
    assert(rmi4_scale(1080, 1080, false) == 65535);
    assert(rmi4_scale(540, 1080, false) == 32767);
    assert(rmi4_scale(5000, 1080, false) == 65535);
    assert(rmi4_scale(0, 1080, true) == 65535);
    assert(rmi4_scale(1080, 1080, true) == 0);
    assert(rmi4_scale(100, 0, false) == 0);
    return 0;
}}
"""
        with tempfile.TemporaryDirectory() as td:
            c_path = Path(td) / "test.c"
            bin_path = Path(td) / "test"
            c_path.write_text(harness, encoding="utf-8")
            subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", str(c_path), "-o", str(bin_path)], check=True)
            subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    unittest.main()
