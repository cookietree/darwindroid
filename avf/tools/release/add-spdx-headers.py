#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# REUSE-IgnoreStart (this tool writes SPDX tags, so its text holds them)
"""Add REUSE-style SPDX headers (SPDX-FileCopyrightText + SPDX-License-Identifier) where they are missing.

    python3 -I add-spdx-headers.py [--root DIR] [--holder NAME] [--year YEAR] [--apply] [PATH ...]

Dry run by default: prints, per file, the lines it would add and where. --apply writes them. Running it twice changes nothing.

Which files: PATHs if given (relative to ROOT), else every file git would publish under ROOT (`git ls-files` plus
`git ls-files --others --exclude-standard`). ROOT defaults to $REPO_ROOT, else the git top level of the current directory.
The holder defaults to $SPDX_HOLDER, else "DarwinDroid contributors"; the year to $SPDX_YEAR, else 2026.

What it does per file:
  - comment-capable sources (.c .h .cpp .mm .java .py .sh .xml): with no SPDX-License-Identifier, a header with the file's
    license (RULES, first match) and its copyright lines (ours plus upstream holders for adapted files); with a license line
    but no SPDX-FileCopyrightText, only the copyright lines, just above the existing license line;
  - files that cannot carry a comment, or whose header would be noise (JSON, patches, logs, Markdown, .gitignore): skipped,
    REUSE.toml covers them;
  - BLOCKED files: skipped with the reason, until a provenance problem is fixed.

Shebang lines (and a Python coding line) stay first; an XML declaration stays first. Comment style follows the file: a C file
whose first line opens a /* */ comment gets /* */ lines, other C-family files get //.

Afterwards: `reuse lint` (pip install reuse) checks the whole tree against REUSE.toml and LICENSES/.
"""
import argparse
import fnmatch
import os
import re
import subprocess
import sys
from pathlib import Path

LICENSE_DEFAULT = 'BSD-2-Clause-Patent'

# (glob on the repository-relative POSIX path, SPDX license expression, upstream copyright holders). First match wins.
# Upstream holders are the names (and years, where known) the upstream LICENSE files give (see THIRD_PARTY_NOTICES.md); they
# are written as given, while the project's own holder gets --year in front.
RULES = [
    ('avf/app/stubs/*', 'Apache-2.0', ['The Android Open Source Project']),
    ('avf/kext/AVFInput/*', LICENSE_DEFAULT, ['2026 macOS-DroidVM contributors']),
    ('avf/kext/AVFVirtioBlock/*', LICENSE_DEFAULT, ['2026 ArmVirtPlatform contributors']),
    ('avf/kext/AVFDisplayLink/*', LICENSE_DEFAULT, ['2026 ArmVirtPlatform contributors']),
    ('avf/kext/AVFVsock/*', LICENSE_DEFAULT, ['2026 ArmVirtPlatform contributors']),
    ('avf/kext/AVFAccelerator/*', LICENSE_DEFAULT, ['2026 macOS-DroidVM contributors']),
    ('avf/metal/AVFSoftMetal.mm', LICENSE_DEFAULT, ['2026 macOS-DroidVM contributors']),
    ('avf/disk/stage-avf-disk.py', LICENSE_DEFAULT, ['2026 UniXNU contributors']),
    ('*', LICENSE_DEFAULT, []),
]

# Files whose header must wait for a provenance fix (none at the moment).
BLOCKED = {}

SKIP_SUFFIXES = {'.json', '.patch', '.diff', '.txt', '.md', '.dts', '.toml', '.png', '.heic'}
SKIP_NAMES = {'.gitignore', 'LICENSE', 'THIRD_PARTY_NOTICES.md', 'REUSE.toml'}
C_FAMILY = {'.c', '.h', '.cpp', '.cc', '.mm', '.m', '.java', '.kt'}
HASH_FAMILY = {'.py', '.sh'}
XML_FAMILY = {'.xml'}

LICENSE_RE = re.compile(r'SPDX-License-Identifier:')
COPYRIGHT_RE = re.compile(r'SPDX-FileCopyrightText:')
CODING_RE = re.compile(r'^[ \t\f]*#.*?coding[:=]')
HEADER_SCAN_LINES = 30


def git_files(root):
    def run(*args):
        result = subprocess.run(['git', '-C', str(root), *args, '-z'], capture_output=True, check=True)
        return [p for p in result.stdout.decode().split('\0') if p]
    return sorted(set(run('ls-files')) | set(run('ls-files', '--others', '--exclude-standard')))


def rule_for(path):
    for pattern, license_id, holders in RULES:
        if fnmatch.fnmatchcase(path, pattern):
            return license_id, holders
    raise AssertionError(path)


def comment(style, text):
    return {'//': f'// {text}', '/*': f'/* {text} */', '#': f'# {text}', 'xml': f'<!-- {text} -->'}[style]


def style_for(path, lines):
    suffix = Path(path).suffix
    if suffix in C_FAMILY:
        first = lines[0].lstrip() if lines else ''
        return '/*' if suffix in {'.c', '.h'} and first.startswith('/*') else '//'
    if suffix in HASH_FAMILY:
        return '#'
    if suffix in XML_FAMILY:
        return 'xml'
    return None


def insertion_point(style, lines):
    """Index of the first line a header may precede: after a shebang (and a Python coding line), or an XML declaration."""
    at = 0
    if style == '#':
        if lines and lines[0].startswith('#!'):
            at = 1
        if len(lines) > at and CODING_RE.match(lines[at]):
            at += 1
    elif style == 'xml' and lines and lines[0].lstrip().startswith('<?xml'):
        at = 1
    return at


def plan(path, text, holder, year):
    """(new text, description) or (None, reason)."""
    if path in BLOCKED:
        return None, 'BLOCKED: ' + BLOCKED[path]
    name, suffix = Path(path).name, Path(path).suffix
    if name in SKIP_NAMES or suffix in SKIP_SUFFIXES:
        return None, 'skip (REUSE.toml)'
    lines = text.splitlines(keepends=True)
    style = style_for(path, lines)
    if style is None:
        return None, 'skip (no comment syntax known; add to REUSE.toml)'
    head = lines[:HEADER_SCAN_LINES]
    has_license = any(LICENSE_RE.search(line) for line in head)
    has_copyright = any(COPYRIGHT_RE.search(line) for line in head)
    if has_license and has_copyright:
        return None, 'ok'
    license_id, upstream = rule_for(path)
    holders = [f'{year} {holder}', *upstream]
    copyright_lines = [comment(style, f'SPDX-FileCopyrightText: {h}') + '\n' for h in holders]
    if has_license:
        index = next(i for i, line in enumerate(head) if LICENSE_RE.search(line))
        existing = lines[index]
        if existing.lstrip().startswith('/*') and not existing.rstrip().endswith('*/'):
            return None, 'MANUAL: the license line opens a multi-line /* */ comment'
        indent = existing[:len(existing) - len(existing.lstrip())]
        styled = [indent + line for line in copyright_lines]
        if existing.lstrip().startswith('/*'):
            styled = [indent + comment('/*', f'SPDX-FileCopyrightText: {h}') + '\n' for h in holders]
        new = lines[:index] + styled + lines[index:]
        return ''.join(new), f'add {len(styled)} copyright line(s) above line {index + 1}'
    header = copyright_lines + [comment(style, f'SPDX-License-Identifier: {license_id}') + '\n']
    at = insertion_point(style, lines)
    if at and lines[at - 1] and not lines[at - 1].endswith('\n'):
        lines[at - 1] += '\n'
    new = lines[:at] + header + lines[at:]
    return ''.join(new), f'add {license_id} header ({len(header)} lines) at line {at + 1}'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--root', type=Path, default=os.environ.get('REPO_ROOT'))
    parser.add_argument('--holder', default=os.environ.get('SPDX_HOLDER', 'DarwinDroid contributors'))
    parser.add_argument('--year', default=os.environ.get('SPDX_YEAR', '2026'))
    parser.add_argument('--apply', action='store_true', help='write the changes (default: dry run)')
    parser.add_argument('paths', nargs='*')
    args = parser.parse_args()

    root = args.root
    if root is None:
        root = Path(subprocess.run(['git', 'rev-parse', '--show-toplevel'], capture_output=True, text=True,
                                   check=True).stdout.strip())
    root = root.resolve()
    paths = [Path(p).as_posix() for p in args.paths] if args.paths else git_files(root)

    counts = {}
    for path in paths:
        file = root / path
        if not file.is_file():
            continue
        try:
            text = file.read_text(encoding='utf-8')
        except UnicodeDecodeError:
            print(f'{path}: skip (not UTF-8 text)')
            continue
        new, what = plan(path, text, args.holder, args.year)
        kind = what.split(' ', 1)[0].rstrip(':')
        counts[kind] = counts.get(kind, 0) + 1
        if new is None:
            if what != 'ok' and not what.startswith('skip (REUSE'):
                print(f'{path}: {what}')
            continue
        print(f'{path}: {what}')
        if args.apply:
            file.write_text(new, encoding='utf-8')
    print(('applied: ' if args.apply else 'dry run: ') + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())))
    return 1 if counts.get('BLOCKED') or counts.get('MANUAL') else 0


if __name__ == '__main__':
    sys.exit(main())
# REUSE-IgnoreEnd
