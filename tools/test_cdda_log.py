"""Exercise the real Tk layout without connecting to a game."""
import unittest
from unittest.mock import patch

try:
    import tkinter as tk
except ImportError:
    tk = None


@unittest.skipIf(tk is None, "Tk is not installed")
class LogLayoutTests(unittest.TestCase):
    def test_tab_labels_fit_after_narrowing_and_widening(self):
        from cdda_log import LogWindow, PAGES

        try:
            root = tk.Tk()
        except tk.TclError as exc:
            self.skipTest(str(exc))
        self.addCleanup(root.destroy)
        root.attributes("-alpha", 0)
        with patch.object(LogWindow, "poll"), patch.object(LogWindow, "drain"):
            window = LogWindow(root, 0)
            for width in (590, 380, 800, 380, 590):
                with self.subTest(width=width):
                    root.geometry(f"{width}x700")
                    root.update()
                    rows = {}
                    for title, button in zip(PAGES, window.buttons):
                        self.assertEqual(button.cget("text"), title)
                        self.assertGreaterEqual(button.winfo_width(), button.winfo_reqwidth())
                        rows.setdefault(button.winfo_y(), []).append(button)
                    for buttons in rows.values():
                        self.assertEqual(buttons[0].winfo_x(), 0)
                        end = buttons[-1].winfo_x() + buttons[-1].winfo_width()
                        self.assertEqual(end, window.tabs.winfo_width())


if __name__ == "__main__":
    unittest.main()
