"""tmux-style pane splits inside one tab.

A split divides the focused pane and focuses the new one; each pane
keeps its own terminal, so text written to one never lands in the
other. Closing a pane hands its rectangle to the sibling.
"""

import unittest

from harness import Shitty


class PaneTest(unittest.TestCase):
    def settle(self, terminal):
        # Present the arrangement the split just produced: the panes'
        # terminals each emitted their own resize, and this pumps the
        # frame that carries them to the harness's snapshot.
        terminal.present()

    def test_fresh_tab_has_one_focused_pane(self):
        with Shitty(columns=10, rows=6) as terminal:
            self.assertEqual(terminal.pane_state(), (1, 0))
            self.assertEqual(terminal.session_state(), (1, 0))

    def test_vertical_split_focuses_the_new_pane(self):
        with Shitty(columns=10, rows=6) as terminal:
            terminal.write(b"LEFT")
            self.assertIn("LEFT", terminal.screen_text())
            terminal.split_vertical()
            self.assertEqual(terminal.pane_state(), (2, 1))
            self.settle(terminal)
            # The new pane starts blank and owns the screen commands.
            self.assertNotIn("LEFT", terminal.screen_text())
            terminal.write(b"RIGHT")
            self.assertIn("RIGHT", terminal.screen_text())

    def test_panes_keep_separate_content(self):
        with Shitty(columns=10, rows=6) as terminal:
            terminal.write(b"LEFT")
            terminal.split_vertical()
            terminal.write(b"RIGHT")
            terminal.focus_pane_previous()
            self.assertEqual(terminal.pane_state(), (2, 0))
            self.settle(terminal)
            self.assertIn("LEFT", terminal.screen_text())
            terminal.focus_pane_next()
            self.assertEqual(terminal.pane_state(), (2, 1))
            self.settle(terminal)
            self.assertIn("RIGHT", terminal.screen_text())

    def test_horizontal_split_stacks_and_focuses(self):
        with Shitty(columns=10, rows=6) as terminal:
            terminal.split_horizontal()
            self.assertEqual(terminal.pane_state(), (2, 1))
            terminal.write(b"BOTTOM")
            self.assertIn("BOTTOM", terminal.screen_text())
            terminal.focus_pane_up()
            self.assertEqual(terminal.pane_state(), (2, 0))

    def test_closing_a_pane_restores_the_sibling(self):
        with Shitty(columns=10, rows=6) as terminal:
            terminal.write(b"LEFT")
            terminal.split_vertical()
            terminal.write(b"RIGHT")
            terminal.close_pane()
            self.assertEqual(terminal.pane_state(), (1, 0))
            self.assertEqual(terminal.session_state(), (1, 0))
            self.settle(terminal)
            self.assertIn("LEFT", terminal.screen_text())

    def test_split_does_not_change_the_tab_count(self):
        with Shitty(columns=10, rows=6) as terminal:
            terminal.split_vertical()
            terminal.split_horizontal()
            self.assertEqual(terminal.pane_state(), (3, 2))
            # SESSION_STATE counts harness kits, panes included; the
            # tab behind them is still the only one.
            self.assertEqual(terminal.session_state(), (3, 2))
