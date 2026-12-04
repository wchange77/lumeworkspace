# SPDX-License-Identifier: GPL-3.0-only
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from apply_branding import DEFAULT_CONFIG_PATH, load_config
from desktop_theme import MARKER, SLINT_RULE, UI_DIR, apply_desktop_theme, recolour, role_for, token_for

LUMEBOX = {"canvas": "#0b0f14", "panel": "#141a22", "border": "#283342", "accent": "#1d5d9b",
           "text": "#f2f5f9", "text_secondary": "#a4b0c0", "success": "#6bd292",
           "warning": "#f2c166", "error": "#f08a8a"}


class DesktopThemeTest(unittest.TestCase):
    def setUp(self):
        self.theme = load_config(DEFAULT_CONFIG_PATH)["desktop_theme"]

    def test_tokens_keep_the_lumebox_palette(self):
        for name, value in LUMEBOX.items():
            self.assertEqual(self.theme["tokens"][name], value, name)
        for owner, token in self.theme["globals"].items():
            self.assertIn(token, self.theme["tokens"], owner)

    def test_role_comes_from_the_property_name(self):
        self.assertEqual(role_for("background"), "fill")
        self.assertEqual(role_for("selection-background-color"), "fill")
        self.assertEqual(role_for("color"), "ink")
        self.assertEqual(role_for("text-color"), "ink")
        self.assertEqual(role_for("border-color"), "line")
        self.assertEqual(role_for("outline-color"), "line")
        self.assertEqual(role_for("hover"), "fill")

    def test_light_surfaces_turn_dark_and_dark_text_turns_light(self):
        self.assertEqual(token_for("white", "fill"), "panel")
        self.assertEqual(token_for("#f8fafc", "fill"), "sunken")
        self.assertEqual(token_for("#24272d", "ink"), "text")
        self.assertEqual(token_for("#22324a", "ink"), "text")
        self.assertEqual(token_for("#275188", "ink"), "accent_text")
        self.assertEqual(token_for("#667085", "ink"), "text_secondary")
        self.assertEqual(token_for("white", "ink"), "on_accent")
        self.assertEqual(token_for("#d7dfe9", "line"), "border")
        self.assertEqual(token_for("#3564e3", "fill"), "accent")
        self.assertEqual(token_for("#d92d20", "fill"), "error_fill")
        self.assertEqual(token_for("#b42318", "ink"), "error")
        self.assertEqual(token_for("#00000080", "ink"), "text_secondary")
        self.assertIsNone(token_for("#00000000", "ink"))
        self.assertIsNone(token_for("#ffffff00", "ink"))

    def test_scrims_video_black_and_other_hues_are_kept(self):
        self.assertIsNone(token_for("#00000042", "fill"))
        self.assertIsNone(token_for("#76aeea26", "fill"))
        self.assertEqual(token_for("#15223850", "fill"), "scrim")
        self.assertIsNone(token_for("black", "fill"))
        self.assertIsNone(token_for("#7d57b9", "fill"))

    def test_recolour_skips_strings_comments_and_names(self):
        text = ('export global WorkbenchStyle {\n    out property <color> canvas: #edf2f8;\n}\n'
                'export component C {\n'
                '    in-out property <string> privacy-black-screen: "Use a black screen #ffffff";\n'
                '    // white text on #ffffff\n'
                '    Rectangle { background: white; Text { color: root.on ? #24272d : #00000080; } }\n'
                '    shadow-color: #00000042;\n'
                '}\n')
        new, changes, kept = recolour(text, "c.slint", self.theme)
        self.assertIn('"Use a black screen #ffffff"', new)
        self.assertIn("// white text on #ffffff", new)
        self.assertIn("canvas: #0b0f14;", new)
        self.assertIn("background: #141a22;", new)
        self.assertIn("color: root.on ? #f2f5f9 : #a4b0c0;", new)
        self.assertIn("shadow-color: #00000042;", new)
        self.assertEqual([c.owner for c in changes], ["WorkbenchStyle.canvas", "background", "color", "color"])
        self.assertEqual(kept, 1)

    def test_shared_accent_keeps_its_fill_and_gets_legible_text_and_lines(self):
        text = ('export component C {\n'
                '    Rectangle { background: WorkbenchStyle.accent; }\n'
                '    Text { color: WorkbenchStyle.accent; }\n'
                '    Rectangle { border-color: WorkbenchStyle.accent; }\n'
                '    TextEdit { link-color: WorkbenchStyle.accent-hover; }\n'
                '}\n')
        new, changes, _ = recolour(text, "c.slint", self.theme)
        self.assertIn("background: WorkbenchStyle.accent;", new)
        self.assertIn("color: #7fb2e5;", new)
        self.assertIn("border-color: #4c8dd0;", new)
        self.assertIn("WorkbenchStyle.accent-hover", new)
        self.assertEqual([c.role for c in changes], ["ink", "line"])

    def test_apply_switches_widget_style_and_runs_once(self):
        with TemporaryDirectory() as temp:
            root = Path(temp)
            (root / UI_DIR).mkdir(parents=True)
            (root / SLINT_RULE).parent.mkdir(parents=True)
            (root / SLINT_RULE).write_text('cmd = {"--style", "fluent-light"}\n', encoding="utf-8")
            ui = root / UI_DIR / "panel.slint"
            ui.write_text("export component P { Rectangle { background: white; } }\n", encoding="utf-8")
            (root / UI_DIR / "remote_cursor.slint").write_text("Path { fill: #202020; }\n", encoding="utf-8")
            (root / UI_DIR / "._panel.slint").write_bytes(b"\x00\x05\x16\x07\xb0")
            first = apply_desktop_theme(root, {"desktop_theme": self.theme})
            second = apply_desktop_theme(root, {"desktop_theme": self.theme})
            self.assertIn('"--style", "fluent-dark"', (root / SLINT_RULE).read_text(encoding="utf-8"))
            self.assertEqual((first.files, first.total, second.total), (1, 1, 0))
            self.assertEqual(ui.read_text(encoding="utf-8"),
                             MARKER + "export component P { Rectangle { background: #141a22; } }\n")
            self.assertEqual((root / UI_DIR / "remote_cursor.slint").read_text(encoding="utf-8"),
                             "Path { fill: #202020; }\n")

    def test_recolour_preserves_zero_and_coloured_ink_alpha_and_struct_fields(self):
        text = (
            'export component C {\n'
            '    property <brush> grad: @linear-gradient(90deg, #ffffff 0%, #f8fafc 100%);\n'
            '    property <S> item: { background: #ffffff, border-color: #d7dfe9, color: #24272d };\n'
            '    Text { color: root.hidden ? #00000000 : root.err ? #b4231840 : #ffffff80; }\n'
            '}\n'
        )
        new, changes, kept = recolour(text, "c.slint", self.theme)
        self.assertIn("@linear-gradient(90deg, #141a22 0%, #10151c 100%);", new)
        self.assertIn("{ background: #141a22, border-color: #283342, color: #f2f5f9 }", new)
        self.assertIn("root.hidden ? #00000000 : root.err ? #f08a8a40 : #ffffff80;", new)
        self.assertEqual([c.role for c in changes], ["fill", "fill", "fill", "line", "ink", "ink", "ink"])
        self.assertEqual(kept, 1)


if __name__ == "__main__":
    unittest.main()
