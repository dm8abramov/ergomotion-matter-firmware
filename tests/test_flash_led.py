import json
import unittest

from tools.usb import prepare, read_diag


class Console:
    def __init__(self, help_reply):
        self.replies = {
            b'HELP\n': help_reply,
            b'FLASH LED\n': b'{"type":"status","status_led":"update"}\n',
        }
        self.pending = b''
        self.commands = []

    def write(self, command):
        self.commands.append(command)
        self.pending = self.replies[command]

    @property
    def in_waiting(self):
        return min(len(self.pending), 10)

    def read(self, count):
        chunk, self.pending = self.pending[:count], self.pending[count:]
        return chunk


class FlashLedTest(unittest.TestCase):
    def test_waits_until_color_is_written(self):
        port = Console(b'{"type":"help","commands":["MATTER CODE","FLASH LED"]}\n')
        self.assertTrue(prepare(port))
        self.assertEqual(port.commands, [b'HELP\n', b'FLASH LED\n'])
        self.assertEqual(port.pending, b'')

    def test_skips_led_if_unavailable(self):
        port = Console(b'{"type":"help","commands":[]}\n')
        self.assertFalse(prepare(port))
        self.assertEqual(port.commands, [b'HELP\n'])


class UsbDiagTest(unittest.TestCase):
    def test_reads_fragmented_snapshot_and_skips_other_records(self):
        for error in (None, 'matter_busy', 'matter_not_ready'):
            with self.subTest(error=error):
                port = Console(b'{"type":"help","commands":["DIAG"]}\n')
                data = {'type': 'diag', 'wifi_rssi_dbm': None, 'wifi_events': {'disconnect_count': 1}}
                if error:
                    data['error'] = error
                else:
                    data['fabrics'] = [{'admin_vendor': 'Apple'}]
                port.replies[b'DIAG\n'] = b'boot\n{"type":"status"}\n' + json.dumps(data).encode() + b'\n'
                self.assertEqual(read_diag(port), data)
                self.assertEqual(port.commands, [b'HELP\n', b'DIAG\n'])

    def test_explains_older_firmware(self):
        port = Console(b'{"type":"help","commands":["MATTER CODE","FLASH LED"]}\n')
        with self.assertRaisesRegex(ValueError, 'не поддерживает'):
            read_diag(port)
        self.assertEqual(port.commands, [b'HELP\n'])
