#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the files we would publish for things that must not be published. Read-only; exits 1 when it finds any.

    python3 -I check-publishable.py [--root DIR] [--max-run N] [PATH ...]

Which files: PATHs if given (relative to ROOT), else what git would publish (`git ls-files` plus `git ls-files --others
--exclude-standard`). ROOT defaults to $REPO_ROOT, else the git top level of the current directory.

Checks:
  - binaries: NUL bytes, Mach-O, ELF, zip/APK, gzip, or anything over 1 MiB (GIF/MP4 under media/: up to 4 MiB);
  - machine paths: /Users/NAME, /home/NAME (except /home/$BUILDER as written in scripts), /private/tmp/claude-..., C:\\Users\\...;
  - private network addresses (10/8, 172.16/12, 192.168/16; the guest's virtual NAT 10.0.2.0/24 aside) and e-mail addresses
    (noreply and example addresses aside);
  - agent and session identifiers: Orca session, task and dispatch IDs, scratchpad directories;
  - Apple disassembly: a run of more than --max-run (default 6) consecutive lines that read as arm64 instructions.
Extra patterns: $PUBLISH_DENY, a '|'-separated list of regular expressions (a user name, a host name, a device serial).
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

MAX_BYTES = 1 << 20
MEDIA_SUFFIXES, MEDIA_MAX_BYTES = ('.gif', '.mp4'), 4 << 20   # the demo recordings in media/ (REUSE.toml)
MAGIC = {b'\xcf\xfa\xed\xfe': 'Mach-O', b'\xce\xfa\xed\xfe': 'Mach-O', b'\xca\xfe\xba\xbe': 'Mach-O fat', b'\x7fELF': 'ELF',
         b'PK\x03\x04': 'zip/APK', b'\x1f\x8b': 'gzip'}
PATTERNS = [
    ('machine path', re.compile(r'/Users/(?!NAME\b|USER\b|<)[A-Za-z0-9._-]+|/private/tmp/claude-[^\s`\'")]*|\bclaude-\d{3}\b'
                                r'|[A-Za-z]:\\\\?Users\\\\?[^\\\s]+|/mnt/[a-z]/Users/[^/\s]+')),
    ('home directory', re.compile(r'/home/(?!\$|builder\b|<)[a-z_][a-z0-9_-]*')),
    ('private address', re.compile(r'\b(?:10\.(?!0\.2\.)\d{1,3}|172\.(?:1[6-9]|2\d|3[01])|192\.168)\.\d{1,3}\.\d{1,3}\b')),
    ('e-mail', re.compile(r'\b[A-Za-z0-9._%+-]+@(?!localhost\b|example\.|users\.noreply\.github\.com|anthropic\.com)'
                          r'[A-Za-z0-9-]+\.[A-Za-z0-9.-]+\b')),
    ('agent id', re.compile(r'orca_session_id|\btask_[0-9a-f]{10,}\b|\bctx_[0-9a-f]{10,}\b|/scratchpad/')),
]
INSTRUCTION = re.compile(r'^\s*(?:[+/;#*-]+\s*)?(?:(?:0x)?[0-9a-f]{6,}:?\s+)?(?:(?:[0-9a-f]{2} ){3}[0-9a-f]{2}\s+|[0-9a-f]{8}\s+)?(?:ldr|ldrb|ldrh|ldur|str|strb|stur|stp|ldp|adrp|add|sub|'
                         r'subs|mov|movk|movz|orr|and|eor|lsl|lsr|cmp|ccmp|csel|fcsel|bl|blr|br|b|b\.\w+|cbz|cbnz|tbz|tbnz|ret|'
                         r'retab|pacibsp|autibsp|paciza|braa|blraa|blraaz|bti|nop)\s+[^\n]*$', re.I)


def git_files(root):
    def run(*args):
        result = subprocess.run(['git', '-C', str(root), *args, '-z'], capture_output=True, check=True)
        return [p for p in result.stdout.decode().split('\0') if p]
    return sorted(set(run('ls-files')) | set(run('ls-files', '--others', '--exclude-standard')))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--root', type=Path, default=os.environ.get('REPO_ROOT'))
    parser.add_argument('--max-run', type=int, default=6)
    parser.add_argument('paths', nargs='*')
    args = parser.parse_args()
    root = args.root or Path(subprocess.run(['git', 'rev-parse', '--show-toplevel'], capture_output=True, text=True,
                                            check=True).stdout.strip())
    root = root.resolve()
    patterns = list(PATTERNS)
    if os.environ.get('PUBLISH_DENY'):
        patterns.append(('deny list', re.compile(os.environ['PUBLISH_DENY'])))
    paths = args.paths or git_files(root)
    # This script spells out the patterns it looks for, so it would always find itself.
    me = Path(__file__).resolve()
    paths = [p for p in paths if (root / p).resolve() != me]

    findings = 0
    def report(path, line, kind, text):
        nonlocal findings
        findings += 1
        print(f'{path}:{line}: {kind}: {text[:160]}')

    for path in paths:
        file = root / path
        if not file.is_file():
            continue
        data = file.read_bytes()
        if str(path).startswith('media/') and Path(path).suffix in MEDIA_SUFFIXES:
            if len(data) > MEDIA_MAX_BYTES:
                report(path, 0, 'large file', f'{len(data)} bytes')
            continue
        if len(data) > MAX_BYTES:
            report(path, 0, 'large file', f'{len(data)} bytes')
        kind = next((name for magic, name in MAGIC.items() if data.startswith(magic)), None)
        if kind or b'\0' in data[:8192]:
            report(path, 0, 'binary', kind or 'NUL bytes')
            continue
        text = data.decode('utf-8', errors='replace')
        run_start, run_length = 0, 0
        for number, line in enumerate(text.splitlines(), 1):
            for name, pattern in patterns:
                match = pattern.search(line)
                if match:
                    report(path, number, name, match.group(0))
            if INSTRUCTION.match(line):
                if run_length == 0:
                    run_start = number
                run_length += 1
            else:
                if run_length > args.max_run:
                    report(path, run_start, 'disassembly', f'{run_length} consecutive instruction lines')
                run_length = 0
        if run_length > args.max_run:
            report(path, run_start, 'disassembly', f'{run_length} consecutive instruction lines')
    print(f'{len(paths)} files checked, {findings} finding(s)', file=sys.stderr)
    return 1 if findings else 0


if __name__ == '__main__':
    sys.exit(main())
