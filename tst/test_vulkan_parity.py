# Copyright (C) 2026 Shitty team
# MIT licensed
# See the file LICENSE.MIT for the full license.

import os
import sys
import unittest

from harness import Shitty


REQUIRED = os.environ.get("SHITTY_TEST_VULKAN_REQUIRED") == "1"
VULKAN_ENVIRONMENT = {
    "SHITTY_TEST_VULKAN": "1",
    # Exercise fractional coverage and the float push-constant field, not
    # only the one-pixel fallback used by the headless fontpack.
    "SHITTY_TEST_BOX_STROKE": "1.5",
}

SCENES = (
    (
        "text and attributes",
        "\x1b[?25lplain \x1b[1mbold\x1b[0m \x1b[4munder\x1b[0m"
        "\x1b[2;1H\x1b[7minverse\x1b[0m \x1b[31mred on \x1b[44mblue\x1b[0m",
    ),
    (
        "block mosaic",
        "\x1b[?25l\x1b[48;5;16m\x1b[38;2;255;80;0m"
        "\x1b[1;1H██▀▄▌▐\x1b[2;1H▖▗▘▝▚▞\x1b[3;1H░▒▓▁▏▕",
    ),
    (
        "box drawing",
        "\x1b[?25l"
        "\x1b[1;1H─━┄┅┈┉╌╍"
        "\x1b[2;1H┌┯┓╞╪╡"
        "\x1b[3;1H╔═╦═╗╠╬╣"
        "\x1b[4;1H╭─╮╱╲╳"
        "\x1b[5;1H╴╵╶╷╸╹╺╻╼╽╾╿"
        "\x1b[6;1H⎺⎻⎼⎽⎾⎿⏋⏌",
    ),
    (
        "cursor over content",
        "\x1b[38;5;120mcursor here\x1b[1;3H",
    ),
    (
        "sixel patches",
        "\x1b[?25l\x1b[44mtext"
        "\x1bPq#1;2;100;0;0#2;2;0;100;0#1!20~$!10?!10F-#2!13N\x1b\\",
    ),
)


@unittest.skipUnless(sys.platform.startswith("linux"), "Vulkan shadow is Linux-only")
class VulkanParityTest(unittest.TestCase):
    # The reference renderer and the compute shader implement one visual
    # contract twice - most recently the synthesized box/block coverage.
    # This drives both over identical frames and compares the pixels:
    # integer blending on the CPU against float blending on the GPU
    # differs by at most a rounding step per channel.
    TOLERANCE = 3

    def compare(self, name, text):
        with Shitty(
            columns=20,
            rows=6,
            glyph_px=8,
            glyph_py=16,
            extra_environment=VULKAN_ENVIRONMENT,
        ) as terminal:
            if not terminal.vulkan_shadow():
                if REQUIRED:
                    self.fail("vulkan shadow required but unavailable")
                self.skipTest("no vulkan device for the headless surface")
            terminal.write(text.encode())
            terminal.present()
            reference = terminal.reference_image()
            vulkan = terminal.vulkan_image()
        self.assertEqual(reference[:2], vulkan[:2], f"{name}: image sizes differ")
        worst = 0
        offenders = 0
        for index in range(len(reference[2])):
            delta = abs(reference[2][index] - vulkan[2][index])
            worst = max(worst, delta)
            if delta > self.TOLERANCE:
                offenders += 1
        self.assertEqual(
            offenders,
            0,
            f"{name}: {offenders} channels differ by more than "
            f"{self.TOLERANCE} (worst {worst})",
        )

    def test_scene_parity(self):
        for name, text in SCENES:
            with self.subTest(scene=name):
                self.compare(name, text)

    def selection_parity(self, name, split, first, last):
        """Select across rows inside one pane of a split and compare the
        renderers pixel for pixel.

        A linear selection covers whole rows between its endpoints, and
        the shader compares window cells against a pane-local rect: with
        no pane bound it painted those rows straight across the divider
        into the sibling pane, which the reference renderer never does.
        """
        glyph_px = 4
        glyph_py = 6
        with Shitty(
            columns=40,
            rows=8,
            glyph_px=glyph_px,
            glyph_py=glyph_py,
            extra_environment=VULKAN_ENVIRONMENT,
        ) as terminal:
            if not terminal.vulkan_shadow():
                if REQUIRED:
                    self.fail("vulkan shadow required but unavailable")
                self.skipTest("no vulkan device for the headless surface")
            for _ in range(8):
                terminal.write(b"0123456789" * 3 + b"\r\n")
            split(terminal)
            # The harness pins a two-pixel border; cell (x, y) starts at
            # (2 + x * glyph_px, 2 + y * glyph_py).
            press_x, press_y = 2 + first[0] * glyph_px, 2 + first[1] * glyph_py
            drag_x, drag_y = 2 + last[0] * glyph_px, 2 + last[1] * glyph_py
            terminal.button(0, True, x=press_x, y=press_y, time=1.0)
            terminal.pointer(drag_x, drag_y)
            reference = terminal.reference_image()
            vulkan = terminal.vulkan_image()
            terminal.button(0, False, x=drag_x, y=drag_y, time=1.2)
            terminal.select_clear()
        self.assertEqual(reference[:2], vulkan[:2], f"{name}: image sizes differ")
        worst = 0
        offenders = 0
        for index in range(len(reference[2])):
            delta = abs(reference[2][index] - vulkan[2][index])
            worst = max(worst, delta)
            if delta > self.TOLERANCE:
                offenders += 1
        self.assertEqual(
            offenders,
            0,
            f"{name} {first}->{last}: {offenders} channels differ by more "
            f"than {self.TOLERANCE} (worst {worst})",
        )

    def test_split_selection_parity(self):
        # Side by side, 40 columns: the left pane holds 0..18, the divider
        # is 19, the right pane 20..39. Select across rows in each, so the
        # run's open middle row is exercised against its pane bound.
        cases = (
            ("left pane", (2, 1), (6, 4)),
            ("right pane", (22, 1), (28, 4)),
            ("ends on the pane's last column", (12, 1), (18, 3)),
        )
        for name, first, last in cases:
            with self.subTest(selection=name):
                self.selection_parity(
                    name, lambda terminal: terminal.split_vertical(), first, last
                )


if __name__ == "__main__":
    unittest.main()
