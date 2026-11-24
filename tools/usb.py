#!/usr/bin/env python3
"""Read diagnostics or the Matter setup code, or prepare the indicator for a USB upload."""
import argparse
import json
import os
import subprocess
import sys
import time

def ports():
    from serial.tools.list_ports import comports
    return [{'device': p.device, 'description': p.description,
             'serial_number': p.serial_number}
            for p in sorted(comports()) if (p.vid, p.pid) == (0x303A, 0x1001)
            and (sys.platform != 'darwin' or p.device.startswith('/dev/cu.'))]


def check_macos_port_users(device, own_pid=None):
    # A pre-existing opener survives TIOCEXCL. Check both callout/dial-in names.
    aliases = [device]
    if device.startswith('/dev/cu.'):
        aliases.append(device.replace('/dev/cu.', '/dev/tty.', 1))
    result = subprocess.run(['/usr/sbin/lsof', '-Fpc', '--', *aliases],
                            capture_output=True, text=True, timeout=3)
    if result.returncode not in (0, 1) or result.stderr.strip():
        raise RuntimeError('Не удалось проверить занятость USB-порта')
    users = []
    pid = None
    for line in result.stdout.splitlines():
        if line.startswith('p'):
            pid = int(line[1:])
        elif line.startswith('c') and pid != own_pid:
            users.append(f'{line[1:]} (PID {pid})')
    if users:
        raise RuntimeError('USB-порт ESP32 занят: ' + ', '.join(users) +
                           '. Закройте эту программу и подключитесь снова.')


def open_usb(device):
    import serial
    if sys.platform == 'darwin':
        check_macos_port_users(device)
    port = serial.Serial(port=None, baudrate=115200, timeout=0.02, write_timeout=0.2,
                         xonxoff=False, rtscts=False, dsrdtr=False, exclusive=True)
    port.dtr = True
    port.rts = False
    port.port = device
    port.open()
    try:
        if sys.platform == 'darwin':
            import fcntl
            import termios
            # TIOCEXCL also covers programs that do not honor advisory flock.
            fcntl.ioctl(port.fileno(), termios.TIOCEXCL)
            check_macos_port_users(device, own_pid=os.getpid())
    except Exception:
        port.close()
        raise
    return port


def exchange_usb(port, line, expected, timeout=5):
    """Send a console command and wait for a JSON record with the requested fields."""
    port.write((line + '\n').encode('ascii'))
    pending = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        pending.extend(port.read(max(1, port.in_waiting)))
        while b'\n' in pending:
            raw, _, pending = pending.partition(b'\n')
            try:
                obj = json.loads(raw)
            except (ValueError, UnicodeError):
                continue
            if not isinstance(obj, dict):
                continue
            if all(obj.get(key) == value for key, value in expected.items()):
                return obj
        if len(pending) > 16384:
            pending.clear()
    raise TimeoutError('Нет ответа ESP32. Проверьте USB-порт и подключение платы.')


def prepare(port):
    help_record = exchange_usb(port, 'HELP', {'type': 'help'}, timeout=2)
    if 'FLASH LED' not in help_record.get('commands', []):
        return False
    # The sketch acknowledges after the LED task applies the upload color.
    exchange_usb(port, 'FLASH LED', {'type': 'status', 'status_led': 'update'}, timeout=2)
    return True


def read_diag(port):
    help_record = exchange_usb(port, 'HELP', {'type': 'help'})
    if 'DIAG' not in help_record.get('commands', []):
        raise ValueError('Установленная прошивка не поддерживает USB-команду DIAG.')
    return exchange_usb(port, 'DIAG', {'type': 'diag'})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=['code', 'diag', 'flash-led'])
    parser.add_argument('--port', help='Native ESP32-C6 USB port, e.g. /dev/cu.usbmodem2101')
    args = parser.parse_args()
    device = args.port
    if not device:
        devices = [p['device'] for p in ports()]
        if len(devices) != 1:
            parser.error('Укажите --port. Найдено: ' + ', '.join(devices))
        device = devices[0]
    if args.action == 'flash-led':
        try:
            with open_usb(device) as port:
                if prepare(port):
                    return
        except (OSError, ValueError):
            pass  # A blank chip or a ROM bootloader has no running sketch.
        print('Продолжаю прошивку без подтверждения фиолетового света.', file=sys.stderr)
        return
    with open_usb(device) as port:
        if args.action == 'diag':
            print(json.dumps(read_diag(port), ensure_ascii=False, indent=2))
            return
        code = exchange_usb(port, 'MATTER CODE', {'type': 'matter_code'})['code']
        if not isinstance(code, str) or len(code) != 11 or not code.isascii() or not code.isdigit():
            raise ValueError('Плата ещё не вернула код сопряжения. Дождитесь запуска Matter.')
        print(code)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError) as exc:
        sys.exit(str(exc))
