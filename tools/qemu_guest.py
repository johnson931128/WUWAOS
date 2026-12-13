"""Shared QEMU serial/QMP session and host tools for tests and benchmarks."""
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parent.parent
PORTABLE = ROOT / 'build/portable/msys64'


def require_qemu():
    qemu = shutil.which('qemu-system-riscv64')
    if not qemu:
        raise RuntimeError('qemu-system-riscv64 is required')
    return qemu


def run_host_tool(name, *arguments):
    subprocess.run([sys.executable, '-B', str(ROOT / 'tools' / name), *map(str, arguments)],
                   cwd=ROOT, check=True)


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def connect(port):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        try:
            sock = socket.create_connection(('127.0.0.1', port), timeout=1)
            sock.settimeout(None)
            return sock
        except OSError:
            time.sleep(.1)
    raise RuntimeError(f'QEMU did not open localhost port {port}')


class Guest:
    def __init__(self, qemu, folder, disk, swap, label, flash=False, gui=False, harts=1,
                 kernel=None, swap_readonly=False):
        self.log = folder / (label + '.log')
        self.data = bytearray()
        serial_port, qmp_port = free_port(), free_port()
        while qmp_port == serial_port:
            qmp_port = free_port()
        args = [qemu, '-machine', 'virt', '-smp', str(harts), '-m', '128M',
                '-display', 'none', '-monitor', 'none', '-bios', 'default',
                '-serial', f'tcp:127.0.0.1:{serial_port},server=on,wait=on',
                '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
                '-global', 'virtio-mmio.force-legacy=false']
        if flash:
            args += ['-drive', 'if=pflash,unit=0,format=raw,readonly=on,file=build/boot-flash.img']
        else:
            args += ['-kernel', str(kernel or ROOT / 'build/kernel.elf')]
        if gui:
            for device in ['virtio-gpu-device', 'virtio-tablet-device', 'virtio-keyboard-device']:
                args += ['-device', device]
        for image, ident in [(disk, 'fs')] + ([] if flash else [(swap, 'swap')]):
            readonly = ',readonly=on' if ident == 'swap' and swap_readonly else ''
            args += ['-drive', f'file={image},if=none,format=raw,id={ident},cache=writeback{readonly}',
                     '-device', f'virtio-blk-device,drive={ident}']
        self.stderr = (folder / (label + '-qemu.log')).open('wb')
        self.process = subprocess.Popen(args, cwd=ROOT, stdin=subprocess.DEVNULL,
                                        stdout=self.stderr, stderr=subprocess.STDOUT)
        self.serial = self.qmp = self.qmp_file = None
        self.reader = None
        try:
            self.serial = connect(serial_port)
            self.qmp = connect(qmp_port)
            self.qmp.settimeout(5)
            self.qmp_file = self.qmp.makefile('r', encoding='utf-8')
            assert 'QMP' in json.loads(self.qmp_file.readline())
            self.command('qmp_capabilities')
            self.reader = threading.Thread(target=self.read, daemon=True)
            self.reader.start()
            self.wait('wuwaos/> ')
        except BaseException:
            self.close()
            raise

    def read(self):
        try:
            while chunk := self.serial.recv(4096):
                self.data.extend(chunk)
        except OSError:
            pass

    def command(self, name, arguments=None):
        self.qmp.sendall((json.dumps({'execute': name, 'arguments': arguments or {}}) + '\n').encode())
        while line := self.qmp_file.readline():
            response = json.loads(line)
            if 'error' in response:
                raise RuntimeError(response)
            if 'return' in response:
                return response['return']
        raise RuntimeError('QMP disconnected')

    def wait(self, marker, start=0, timeout=45):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if marker.encode() in self.data[start:]:
                return self.data[start:].decode(errors='replace')
            if self.process.poll() is not None:
                break
            time.sleep(.03)
        raise AssertionError(f'Missing {marker!r}; log: {self.log}\n' + self.data[-1600:].decode(errors='replace'))

    def send(self, text):
        for byte in text.encode():
            self.serial.sendall(bytes([byte]))
            time.sleep(.02)

    def shell(self, text, expected='', timeout=45):
        start = len(self.data)
        self.send(text + '\r')
        result = self.wait('wuwaos/> ', start, timeout)
        assert expected in result, (text, expected, result)
        assert 'FAIL:' not in result and '[panic]' not in result and '[trap] Kernel trap' not in result, result
        return result

    def close(self):
        if self.process.poll() is None:
            try:
                if self.qmp_file:
                    self.command('quit')
                else:
                    self.process.terminate()
            except (OSError, RuntimeError, ValueError):
                self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        if self.serial:
            self.serial.close()
        if self.reader:
            self.reader.join(timeout=5)
        if self.qmp_file:
            self.qmp_file.close()
        if self.qmp:
            self.qmp.close()
        self.stderr.close()
        self.log.write_bytes(self.data)
