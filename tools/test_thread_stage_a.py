#!/usr/bin/env python3
"""Build and verify stage A with fresh QEMU disks; never uses normal guest images."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from qemu_guest import Guest, PORTABLE, ROOT, require_qemu, run_host_tool


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gui', action='store_true', help='also exercise headless GPU/TTY creation and keyboard EOF')
    args = parser.parse_args()
    bash = PORTABLE / 'usr/bin/bash.exe'
    targets = ['all', 'build/kernel-disk.elf', 'build/boot-flash.img',
               'build/thread-stage-a-probe.elf', 'test-thread-core', 'test-kmutex']
    if bash.is_file():
        env = dict(os.environ, MSYSTEM='UCRT64', CHERE_INVOKING='1')
        subprocess.run([str(bash), '--noprofile', '--norc', '-c',
                        'export PATH=/ucrt64/bin:/usr/bin:/bin; make -j4 ' + ' '.join(targets)],
                       cwd=ROOT, env=env, check=True)
    else:
        subprocess.run(['make', '-j4', *targets], cwd=ROOT, check=True)
    bundled = PORTABLE / 'ucrt64/bin/qemu-system-riscv64.exe'
    qemu = str(bundled) if bundled.is_file() else require_qemu()
    folder = Path(tempfile.mkdtemp(prefix='thread-stage-a-', dir=ROOT / 'build'))
    disk, swap = folder / 'disk.img', folder / 'swap.img'
    for script, parameters in [
        ('make_disk.py', ['--image', disk, '--kernel', ROOT / 'build/kernel-disk.elf',
                          '--install', ROOT / 'build/thread-stage-a-probe.elf', '/bin/stage-a.elf']),
        ('make_swap.py', ['--image', swap])]:
        run_host_tool(script, *parameters)
    print(f'Test logs and fresh images: {folder}', flush=True)
    guest = Guest(qemu, folder, disk, swap, 'direct')
    try:
        guest.shell('pcb 1', 'process_state=Live TID=1')
        result = guest.shell('run /bin/stage-a.elf', 'PASS: THREAD STAGE A', timeout=90)
        preemptions = re.findall(r'preemptions=(\d+)', result)
        assert len(preemptions) >= 2 and all(int(n) > 0 for n in preemptions[:2]), preemptions
        result = guest.shell('ps', 'Free TCB slots: 31')
        assert 'Free PCB slots: 15' in result
        start = len(guest.data)
        guest.send('workstate\r')
        guest.wait('q: return to shell', start)
        guest.send('q')
        guest.wait('wuwaos/> ', start)
        guest.shell('ps', 'Free TCB slots: 31')
        print('PASS: QEMU lifecycle, waits/cancellation, preemption, VM and raw TTY', flush=True)
    finally:
        guest.close()
    guest = Guest(qemu, folder, disk, swap, 'flash', flash=True)
    try:
        guest.shell('pcb 1', 'process_state=Live TID=1')
        guest.shell('echo disk-boot-ok | cat', 'disk-boot-ok')
        guest.shell('ps', 'Free TCB slots: 31')
        print('PASS: flash -> WUFS -> kernel boot with TCB scheduler', flush=True)
    finally:
        guest.close()
    if args.gui:
        guest = Guest(qemu, folder, disk, swap, 'gui', gui=True)
        try:
            guest.command('input-send-event', {'events': [
                {'type': 'abs', 'data': {'axis': 'x', 'value': round(50 * 32767 / 1279)}},
                {'type': 'abs', 'data': {'axis': 'y', 'value': round(50 * 32767 / 719)}}]})
            guest.command('input-send-event', {'events': [{'type': 'btn', 'data': {'down': True, 'button': 'left'}}]})
            time.sleep(.2)
            guest.command('input-send-event', {'events': [{'type': 'btn', 'data': {'down': False, 'button': 'left'}}]})
            time.sleep(.3)
            result = guest.shell('ps', 'Free TCB slots: 30')
            assert '2 0 shell Waiting event 2' in result, result
            guest.command('send-key', {'keys': [{'type': 'qcode', 'data': 'ctrl'}, {'type': 'qcode', 'data': 'd'}], 'hold-time': 100})
            time.sleep(.4)
            guest.shell('ps', 'Free TCB slots: 31')
            print('PASS: GUI Terminal TCB creation, keyboard EOF and orphan cleanup', flush=True)
        finally:
            guest.close()
    print(f'PASS: stage A regression; logs retained at {folder}', flush=True)


if __name__ == '__main__':
    try:
        main()
    except (AssertionError, OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL: {error}', file=sys.stderr)
        sys.exit(1)
