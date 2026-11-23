import unittest

from tools.usb import prepare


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
