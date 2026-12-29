#!/usr/bin/env python3
"""No `co_await` after `?`, `&&` or `||` in a statement (docs/heap-stack-design.md, 3).

GCC 16.2 makes the call that stands in the branch not taken, in `co_return` and in
the conditions of `while` and `for`; a recursion then has no end.

    check-deep.py [FILE..]    all sources of the tree without arguments
"""
import re
import subprocess
import sys

SKIP = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)


def faults(text):
    text = SKIP.sub(lambda m: re.sub(r'[^\n]', ' ', m.group()), text)
    for m in re.finditer(r'\bco_await\b', text):
        start = max(text.rfind(c, 0, m.start()) for c in ';{}') + 1
        before = re.sub(r'\b(?:auto|>)\s*&&', ' ', text[start:m.start()])
        if re.search(r'\?|&&|\|\|', before):
            yield text.count('\n', 0, m.start()) + 1


def main():
    files = sys.argv[1:] or subprocess.run(
        ['git', 'ls-files', '-co', '--exclude-standard', '*.hpp', '*.cpp', '*.h'],
        capture_output=True, text=True, check=True).stdout.split('\n')
    bad = 0
    for f in filter(None, files):
        try:
            text = open(f, encoding='utf-8', errors='replace').read()
        except FileNotFoundError:
            continue
        if 'co_await' not in text:
            continue
        for line in faults(text):
            bad += 1
            print(f'{f}:{line}: co_await after ?, && or ||: GCC makes the call even when the branch is not taken; use if')
    return 1 if bad else 0


sys.exit(main())
