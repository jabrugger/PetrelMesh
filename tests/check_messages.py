"""Checks that every message of the program has its Spanish text in src/core/messages.cpp.

Usage: python tests/check_messages.py
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent / "src"
# The panel and the tray keep their own texts, in both languages.
OWN_TEXTS = {"dashboard_html.hpp", "tray_main.cpp", "messages.cpp", "messages.hpp"}
LITERAL = r'"(?:[^"\\]|\\.)*"'
LITERALS = rf'{LITERAL}(?:\s*{LITERAL})*'
HOLE = re.compile(r"\{(\d?)\}")

# Where a message is written.
CALLS = re.compile(
    rf'(?:\b(?:msg|tr|localize|json_err|reject)\(|\bsend_json_error\(\d+,|\bthrow\s+[\w:]+\(|\bstd::runtime_error\(|'
    rf'\bout_error\s*=|\.problem\s*=|\.skipped\s*=)\s*({LITERALS})(\s*\+)?')
# Two messages to choose from.
CHOICE = re.compile(rf'\breject\([^;]*?\?\s*({LITERAL})\s*:\s*({LITERAL})\)')
RETURNS = re.compile(rf'return\s+({LITERALS});')
BUILT = re.compile(r'\bthrow\s+[\w:]+\(\s*std::string\(')


def text(literals):
    return "".join(part[1:-1] for part in re.findall(LITERAL, literals))


def catalog(problems):
    source = (ROOT / "core" / "messages.cpp").read_text(encoding="utf-8")
    source = source[source.index("messages = {"):]
    pairs = {}
    for english, spanish in re.findall(rf'\{{({LITERALS}),\s*({LITERALS})\}}', source):
        english, spanish = text(english), text(spanish)
        if english in pairs:
            problems.append(f"repeated in the catalog: {english}")
        pairs[english] = spanish
        holes, used = HOLE.findall(english), HOLE.findall(spanish)
        if len(holes) != len(used):
            problems.append(f"different values in the translation of: {english}")
        if english[-1] in ".:" and english[-1] != spanish[-1]:
            problems.append(f"different ending in the translation of: {english}")
    return pairs


def main():
    problems = []
    pairs = catalog(problems)
    used = set()
    for path in sorted(ROOT.rglob("*.[ch]pp")):
        if path.name in OWN_TEXTS:
            continue
        source = path.read_text(encoding="utf-8")
        where = path.relative_to(ROOT.parent).as_posix()

        def need(message, at):
            used.add(message)
            if message not in pairs:
                problems.append(f"{where}:{source.count(chr(10), 0, at) + 1}: without translation: {message}")

        for m in CALLS.finditer(source):
            if m[2]:
                problems.append(f"{where}:{source.count(chr(10), 0, m.start()) + 1}: use msg() with {{}} instead of +: {text(m[1])}")
            else:
                need(text(m[1]), m.start())
        for m in CHOICE.finditer(source):
            need(text(m[1]), m.start())
            need(text(m[2]), m.start())
        for m in BUILT.finditer(source):
            problems.append(f"{where}:{source.count(chr(10), 0, m.start()) + 1}: use msg() with {{}} instead of std::string() +")
        if path.name == "row_key.cpp":
            for m in RETURNS.finditer(source, source.index("RowKey::problem")):
                if " " in text(m[1]):
                    need(text(m[1]), m.start())
        for m in re.finditer(r'"[^"\n]*[^\x00-\x7f][^"\n]*"', source):
            problems.append(f"{where}:{source.count(chr(10), 0, m.start()) + 1}: text that is not in English: {m[0]}")
    problems += [f"not used any more: {english}" for english in pairs if english not in used and english not in source_text()]
    for p in problems:
        print(p)
    print(f"{len(pairs)} messages, {len(problems)} problems")
    return 1 if problems else 0


def source_text():
    if not hasattr(source_text, "all"):
        source_text.all = "\n".join(p.read_text(encoding="utf-8") for p in ROOT.rglob("*.[ch]pp") if p.name not in OWN_TEXTS)
    return source_text.all


if __name__ == "__main__":
    sys.exit(main())
