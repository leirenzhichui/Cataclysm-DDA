"""Exercise the real Tk layout without connecting to a game."""
import unittest
from unittest.mock import patch

try:
    import tkinter as tk
except ImportError:
    tk = None


@unittest.skipIf(tk is None, "Tk is not installed")
class SurvivalDisplayTests(unittest.TestCase):
    def test_needs_and_legacy_watch(self):
        from cdda_log import target_lines

        target = dict(type="npc", current=True, inside=False, hp=80, max_hp=90, dead=False,
                      work=-1, position=[0, 0, 0], distance=200, confirmed=0, background=1,
                      catch_up=0, last_update=-1)
        self.assertNotIn("困倦", target_lines(target, True)[1])
        target.update(needs_food=True, hunger=60, thirst=80, sleepiness=96)
        self.assertIn("饥饿 60 · 口渴 80 · 困倦 96", target_lines(target, True)[1])
        target.update(needs_food=False)
        self.assertIn("无需进食", target_lines(target, True)[1])
        target.update(type="monster", diet="草食", fullness=25, reserve=83)
        self.assertIn("草食 · 饱腹 25% · 储能 83%", target_lines(target, True)[1])
        target.update(wild_meals=13, forage_stock=121, forage_limit=336, regrowing=2, regrown=10, winter_store=45)
        info = target_lines(target, True)[1]
        self.assertIn("野采 13 次", info)
        self.assertIn("本区草料 121/336 份", info)
        self.assertIn("恢复中 2 格 · 已恢复 10 次", info)
        self.assertIn("越冬 45 份", info)
        target.update(migrations=3, births=1, small_prey=15)
        info = target_lines(target, True)[1]
        self.assertIn("缺粮迁徙 3 次 · 产仔 1 只", info)
        self.assertIn("小型猎物 15 份", info)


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
