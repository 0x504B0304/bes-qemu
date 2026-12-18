#!/usr/bin/env python3
"""Install the Android ARM64 TCG cache for pages without breakpoints."""
import argparse
from pathlib import Path


BUILD_GUARD = '#if defined(__ANDROID__) && defined(__aarch64__)\n'


def android_only(text):
    return BUILD_GUARD + text + '#endif\n'


EDITS = {
    'include/hw/core/cpu.h': (
        ('    QTAILQ_HEAD(, CPUBreakpoint) breakpoints;\n',
         '    QTAILQ_HEAD(, CPUBreakpoint) breakpoints;\n' + android_only(
             '    /* Page tags proven to contain no breakpoint, including CPU breakpoints. */\n'
             '    vaddr breakpoint_free_pages[8];\n')),
    ),
    'cpu-common.c': (
        ('    /* keep all GDB-injected breakpoints in front */\n',
         android_only('    /* Breakpoint insertion shares the list\'s existing CPU synchronization. */\n'
                      '    memset(cpu->breakpoint_free_pages, 0, sizeof(cpu->breakpoint_free_pages));\n') +
         '    /* keep all GDB-injected breakpoints in front */\n'),
    ),
    'accel/tcg/cpu-exec.c': (
        ('    bool match_page = false;\n',
         '    bool match_page = false;\n' + android_only(
             '    vaddr page = pc & TARGET_PAGE_MASK;\n'
             '    unsigned slot = (page >> TARGET_PAGE_BITS) % ARRAY_SIZE(cpu->breakpoint_free_pages);\n'
             '    bool page_empty = true;\n'
             '\n'
             '    if (cpu->breakpoint_free_pages[slot] == (page | 1)) {\n'
             '        return false;\n'
             '    }\n')),
        ('            bool match_bp = false;\n',
         '            bool match_bp = false;\n\n' + android_only('            page_empty = false;\n')),
        ('    if (match_page) {\n        *cflags =',
         android_only('    /* An exact CPU breakpoint that is currently masked may become active. */\n'
                      '    if (page_empty && !match_page) {\n'
                      '        cpu->breakpoint_free_pages[slot] = page | 1;\n'
                      '    }\n') +
         '    if (match_page) {\n        *cflags ='),
    ),
}


def install(qemu: Path) -> None:
    # Validate every anchor before touching the checkout.
    updates = {}
    for relative, edits in EDITS.items():
        path = qemu / relative
        original = path.read_text(encoding='utf-8')
        updated = original
        for anchor, replacement in edits:
            if updated.count(anchor) != 1:
                raise ValueError(f'Unrecognized QEMU breakpoint anchor in {relative}: {anchor.strip()}')
            if replacement not in updated:
                updated = updated.replace(anchor, replacement, 1)
        if updated != original:
            updates[path] = updated
    for path, updated in updates.items():
        path.write_text(updated, encoding='utf-8', newline='\n')


def revert(qemu: Path) -> None:
    """Restore the upstream text so the backport stack can verify its files.

    integrate_qemu.py accepts only exact upstream or exact backported bytes,
    and the QEMU checkout is shared by every ABI build, so each build removes
    this edit before integration. A checkout without it is left unchanged.
    """
    updates = {}
    for relative, edits in EDITS.items():
        path = qemu / relative
        original = path.read_text(encoding='utf-8')
        updated = original
        for anchor, replacement in edits:
            if replacement in updated:
                if updated.count(replacement) != 1:
                    raise ValueError(f'Unrecognized QEMU breakpoint edit in {relative}: {anchor.strip()}')
                updated = updated.replace(replacement, anchor, 1)
        if updated != original:
            updates[path] = updated
    for path, updated in updates.items():
        path.write_text(updated, encoding='utf-8', newline='\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('qemu', type=Path)
    parser.add_argument('--revert', action='store_true', help='remove the edit instead of installing it')
    arguments = parser.parse_args()
    (revert if arguments.revert else install)(arguments.qemu)
