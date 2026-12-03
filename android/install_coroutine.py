#!/usr/bin/env python3
"""Integrate the Android/AArch64 coroutine backend and its regression test."""
import sys
from pathlib import Path


BUILD_GUARD = '#if defined(__ANDROID__) && defined(__aarch64__)\n'
START = ('/* BES Android coroutine backend */\n' + BUILD_GUARD +
         '#include "bes-coroutine-aarch64.c"\n#else\n')
END = '#endif /* BES Android coroutine backend */\n'


def install_file(source: str, destination: Path) -> None:
    content = Path(__file__).with_name(source).read_bytes()
    if not destination.exists() or destination.read_bytes() != content:
        destination.write_bytes(content)


def insert_before(source: str, anchor: str, addition: str) -> str:
    if addition + anchor in source:
        return source
    if source.count(anchor) != 1:
        raise ValueError(f'Unrecognized QEMU coroutine test anchor {anchor.strip()}')
    return source.replace(anchor, addition + anchor)


def install(qemu: Path) -> None:
    util = qemu / 'util'
    upstream = util / 'coroutine-sigaltstack.c'
    source = upstream.read_text(encoding='utf-8')
    if source.startswith(START):
        if not source.endswith(END):
            raise ValueError('Incomplete Android coroutine backend wrapper')
    else:
        upstream.write_text(START + source + END, encoding='utf-8', newline='\n')
    install_file('coroutine-aarch64.c', util / 'bes-coroutine-aarch64.c')

    tests = qemu / 'tests' / 'unit'
    test = tests / 'test-coroutine.c'
    original = test.read_text(encoding='utf-8')
    updated = insert_before(original, 'int main(',
                            BUILD_GUARD + '#include "bes-coroutine-cross-thread.inc"\n#endif\n\n')
    updated = insert_before(updated, '    g_test_add_func("/basic/lifecycle", test_lifecycle);',
                            BUILD_GUARD +
                            '    g_test_add_func("/basic/cross-thread", test_cross_thread);\n#endif\n')
    if updated != original:
        test.write_text(updated, encoding='utf-8', newline='\n')
    install_file('coroutine-cross-thread.inc', tests / 'bes-coroutine-cross-thread.inc')


if __name__ == '__main__':
    install(Path(sys.argv[1]))
