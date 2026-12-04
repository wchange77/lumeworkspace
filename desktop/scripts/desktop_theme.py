# SPDX-License-Identifier: GPL-3.0-only
"""Recolour the upstream Slint UI with the LumeBox dark palette.

Upstream draws a light theme with a few shared style globals and about 250
literal colours spread over its .slint files. Hand edits to those files would
conflict on every upstream merge, so this pass rewrites them in the isolated
build checkout instead:

* properties of the shared style globals get the token named for them in
  branding.json ("desktop_theme.globals"); a global that upstream uses both as
  a fill and as text or a line ("desktop_theme.references") keeps the fill
  colour, and its text and line uses get their own token, since no single blue
  is legible both under white text and as text on a dark panel;
* every other literal gets a token from its role, read from the property it is
  assigned to (fill, text or line), and from its colour family and lightness,
  so a white card becomes a dark panel and dark text becomes light text;
* translucent navy scrims become black at the same opacity, so they still dim a
  dark page, and translucent dark text becomes opaque secondary text;
* other translucent tints and shadows, pure black fills (video letterboxing),
  colours outside the neutral, blue, red, green and amber families, and the
  files listed in "skip_files" (the remote cursor drawn over video) are left as
  they are.

The Slint standard widgets switch from fluent-light to the configured style with
one seam in the Slint build rule.
"""

from __future__ import annotations

import colorsys
import re
from dataclasses import dataclass
from pathlib import Path

from desktop_branding import replace_once


UI_DIR = "apps/desktop/src/gui/ui"
SLINT_RULE = "apps/desktop/xmake/rules/slint.lua"
MARKER = "// LumeWorkspace: LumeBox dark theme applied by desktop/scripts/desktop_theme.py\n"

# Code, string literals and comments; colours are only rewritten in code.
_TOKENS = re.compile(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/', re.S)
_COLOUR = re.compile(r"#[0-9a-fA-F]{8}\b|#[0-9a-fA-F]{6}\b|(?<![\w.-])(?:white|black)(?![\w-])")
_PROPERTY = re.compile(r"(?<![\w.#-])([A-Za-z_][\w-]*)\s*:(?![=:])")
_GLOBAL = re.compile(r"export\s+global\s+([A-Za-z_]\w*)\s*\{")
_NAMED = {"white": "#ffffff", "black": "#000000"}

_INK_NAMES = {"color", "text", "label", "muted", "icon", "colorize", "stroke", "tone"}
_INK_SUFFIXES = ("text", "foreground", "foreground-color", "text-color", "icon", "icon-color",
                 "placeholder", "label", "link-color")
_LINE_SUFFIXES = ("border", "border-color", "outline-color", "separator", "edge", "focus")


@dataclass(frozen=True)
class Change:
    file: str
    owner: str
    old: str
    new: str
    role: str


@dataclass
class ThemeReport:
    files: int = 0
    changes: list[Change] | None = None
    kept: int = 0

    @property
    def total(self) -> int:
        return len(self.changes or [])


def role_for(prop: str) -> str:
    """Fill, ink (text and icons) or line, from the name of the property being set."""
    name = prop.lower()
    if "background" in name or name.endswith(("fill", "surface", "canvas")):
        return "fill"
    if name.endswith(_LINE_SUFFIXES):
        return "line"
    if name in _INK_NAMES or name.endswith(_INK_SUFFIXES):
        return "ink"
    return "fill"


def _parse(colour: str) -> tuple[float, float, float, str]:
    value = _NAMED.get(colour.lower(), colour.lower())
    r, g, b = (int(value[i:i + 2], 16) / 255 for i in (1, 3, 5))
    return r, g, b, value[7:9]


def _family(r: float, g: float, b: float) -> tuple[str, float, float]:
    hue, lightness, saturation = colorsys.rgb_to_hls(r, g, b)
    hue *= 360
    chroma = max(r, g, b) - min(r, g, b)
    if chroma < 0.08:
        family = "neutral"
    elif 190 <= hue <= 255:
        family = "blue" if saturation >= 0.35 else "neutral"
    elif hue < 15 or hue >= 340:
        family = "red"
    elif hue < 65:
        family = "amber" if saturation >= 0.25 else "neutral"
    elif 75 <= hue <= 175:
        family = "green"
    else:
        family = "other"
    return family, lightness, saturation


def _translucent(alpha: str) -> bool:
    return bool(alpha) and int(alpha, 16) < 0xD9


def token_for(colour: str, role: str) -> str | None:
    """Token name for a literal colour in a role, or None to keep the colour."""
    r, g, b, alpha = _parse(colour)
    if alpha and int(alpha, 16) == 0:
        return None  # fully transparent colours must stay transparent
    translucent = _translucent(alpha)
    family, light, sat = _family(r, g, b)
    if translucent and role == "fill" and family in ("neutral", "blue") and 0.02 <= light < 0.3:
        return "scrim"  # navy scrims would lighten a dark page; black at the same opacity dims it
    if translucent and role != "ink":
        return None  # black scrims, shadows and tints over whatever lies beneath
    if family == "other" or (light < 0.02 and role == "fill"):
        return None  # avatar hues and pure black video backgrounds
    if role == "ink":
        if family == "neutral":
            if translucent and light < 0.5:
                return "text_secondary"  # dimmed dark text; drawn opaque on the dark theme
            if light >= 0.85:
                return "on_accent"
            return "text" if light < 0.35 else "text_secondary" if light < 0.6 else "text_disabled"
        if family == "blue":
            if light < 0.25:
                return "text"  # navy headings are dark text with a blue cast
            return "accent_text" if light < 0.6 else "accent_text_light"
        return {"red": "error", "green": "success", "amber": "warning"}[family]
    if role == "line":
        if family == "neutral":
            return "border" if light >= 0.75 else "border_strong" if light >= 0.45 else "line_dark"
        if family == "blue":
            return "accent_line" if light >= 0.75 else "focus"
        return {"red": "error", "green": "success_line", "amber": "warning_line"}[family]
    if family == "neutral":
        if light >= 0.985:
            return "panel"
        if light >= 0.95:
            return "sunken"
        if light >= 0.88:
            return "control"
        if light >= 0.75:
            return "control_hover"
        if light >= 0.5:
            return "strong"
        return "raised"
    if family == "blue":
        if light >= 0.9:
            return "accent_tint"
        if light >= 0.75:
            return "accent_tint_strong"
        if sat >= 0.6 and light >= 0.4:
            return "accent_hover" if light >= 0.58 else "accent" if light >= 0.5 else "accent_pressed"
        if light >= 0.6:
            return "accent_mid"
        return "accent_pressed" if sat >= 0.6 else "raised"
    tint = light >= 0.85
    if family == "red":
        return "error_tint" if tint else "error_fill" if light >= 0.35 else "error_fill_pressed"
    if family == "green":
        return "success_tint" if tint else "success_fill"
    return "warning_tint" if tint else "warning_mid" if light >= 0.7 else "warning_fill"


def _globals(code: str) -> list[tuple[int, int, str]]:
    spans = []
    for match in _GLOBAL.finditer(code):
        depth, end = 1, match.end()
        while depth and end < len(code):
            depth += {"{": 1, "}": -1}.get(code[end], 0)
            end += 1
        spans.append((match.end(), end, match.group(1)))
    return spans


def _owner(code: str, index: int) -> str:
    start = max(code.rfind(";", 0, index), code.rfind("{", 0, index), code.rfind("}", 0, index)) + 1
    paren_depth = 0
    for pos in range(start, index):
        ch = code[pos]
        if ch == "(":
            paren_depth += 1
        elif ch == ")" and paren_depth > 0:
            paren_depth -= 1
        elif ch == "," and paren_depth == 0:
            start = pos + 1
    match = _PROPERTY.search(code, start, index)
    return match.group(1) if match else ""


def recolour(text: str, file: str, theme: dict) -> tuple[str, list[Change], int]:
    tokens = theme["tokens"]
    global_map = theme.get("globals", {})
    references = theme.get("references", {})
    pattern = _COLOUR
    if references:
        names = "|".join(re.escape(name) for name in sorted(references, key=len, reverse=True))
        pattern = re.compile(f"{_COLOUR.pattern}|(?<![\\w.-])(?:{names})(?![\\w-])")
    # Blank out strings and comments with same-length filler so offsets line up.
    code = _TOKENS.sub(lambda m: " " * len(m.group(0)), text)
    spans = _globals(code)
    pieces, changes, kept, last = [], [], 0, 0
    for match in pattern.finditer(code):
        prop = _owner(code, match.start())
        scope = next((name for start, end, name in spans if start <= match.start() < end), None)
        owner = f"{scope}.{prop}" if scope else prop
        old = match.group(0)
        if old in references:
            role = role_for(prop)
            token = None if scope else references[old].get(role)
            if token is not None:
                pieces += [text[last:match.start()], tokens[token]]
                last = match.end()
                changes.append(Change(file, owner, old, tokens[token], role))
            continue
        if scope and owner in global_map:
            token, role = global_map[owner], "global"
        else:
            role = role_for(prop)
            token = token_for(old, role)
        if token is None:
            kept += 1
            continue
        r, g, b, alpha = _parse(old)
        family, light, _ = _family(r, g, b)
        drop_alpha = role == "ink" and family == "neutral" and light < 0.5 and _translucent(alpha)
        new = tokens[token] + ("" if drop_alpha else alpha)
        pieces += [text[last:match.start()], new]
        last = match.end()
        changes.append(Change(file, owner, old, new, role))
    pieces.append(text[last:])
    return "".join(pieces), changes, kept


def apply_desktop_theme(root: Path, config: dict) -> ThemeReport:
    theme = config["desktop_theme"]
    rule = root / SLINT_RULE
    rule.write_text(replace_once(rule.read_text(encoding="utf-8"), '"--style", "fluent-light"',
                                 f'"--style", "{theme["slint_style"]}"', SLINT_RULE), encoding="utf-8")
    report = ThemeReport(changes=[])
    skip = set(theme.get("skip_files", []))
    # macOS writes "._" metadata files on network shares; they are not Slint sources.
    for path in sorted(p for p in (root / UI_DIR).glob("*.slint")
                       if not p.name.startswith("._") and p.name not in skip):
        text = path.read_text(encoding="utf-8")
        if text.startswith(MARKER):
            continue
        new, changes, kept = recolour(text, path.name, theme)
        report.kept += kept
        if changes:
            path.write_text(MARKER + new, encoding="utf-8")
            report.files += 1
            report.changes.extend(changes)
    return report
