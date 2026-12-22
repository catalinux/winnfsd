"""RPC-over-TCP integration probes; run only against a disposable test server.

Usage: py tests/rpc_tcp_test.py --pid TEST_SERVER_PID --case test_01_complete_null
The test server must already be listening on 127.0.0.1:111 (or --port). It is not started
or stopped here. Some probes can leave a server thread spinning or crash it.
"""
import argparse
import ctypes
from ctypes import wintypes
import socket
import struct
import subprocess
import time
import unittest

HOST, PORT = '127.0.0.1', 111
XID = 0x12345678
CALL = struct.pack('!10I', XID, 0, 2, 100000, 2, 0, 0, 0, 0, 0)
RECORD = struct.pack('!I', 0x80000000 | len(CALL)) + CALL
PID = None


def cpu_seconds(pid):
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
    kernel.GetProcessTimes.restype = wintypes.BOOL
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.OpenProcess(0x1000, False, pid)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        created, exited, kernel_time, user_time = (wintypes.FILETIME() for _ in range(4))
        if not kernel.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited),
                                      ctypes.byref(kernel_time), ctypes.byref(user_time)):
            raise ctypes.WinError(ctypes.get_last_error())
        def seconds(value):
            return ((value.dwHighDateTime << 32) | value.dwLowDateTime) / 1e7
        return seconds(kernel_time) + seconds(user_time)
    finally:
        kernel.CloseHandle(handle)


def read_exact(sock, size):
    result = b''
    while len(result) < size:
        data = sock.recv(size - len(result))
        if not data:
            raise AssertionError('connection closed before complete RPC reply')
        result += data
    return result


class RpcTcpTests(unittest.TestCase):
    def connect(self):
        sock = socket.create_connection((HOST, PORT), timeout=2)
        sock.settimeout(2)
        return sock

    def reply(self, sock):
        marker, = struct.unpack('!I', read_exact(sock, 4))
        self.assertTrue(marker & 0x80000000, 'reply is not a final fragment')
        length = marker & 0x7fffffff
        self.assertLessEqual(length, 1024, 'unexpected reply length')
        data = read_exact(sock, length)
        self.assertEqual(data, struct.pack('!6I', XID, 1, 0, 0, 0, 0))

    def test_01_complete_null(self):
        with self.connect() as sock:
            sock.sendall(RECORD)
            self.reply(sock)

    def test_02_tcp_chunks(self):
        with self.connect() as sock:
            sock.sendall(RECORD[:8])
            time.sleep(0.3)
            sock.sendall(RECORD[8:])
            self.reply(sock)

    def test_03_partial_marker(self):
        with self.connect() as sock:
            sock.sendall(RECORD[:2])
            time.sleep(0.3)
            sock.sendall(RECORD[2:])
            self.reply(sock)

    def test_04_multiple_rpc_fragments(self):
        with self.connect() as sock:
            sock.sendall(struct.pack('!I', 20) + CALL[:20] +
                         struct.pack('!I', 0x80000000 | 20) + CALL[20:])
            self.reply(sock)

    def test_05_oversized_fragment(self):
        with self.connect() as sock:
            sock.sendall(struct.pack('!I', 0x80000000 | (1024 * 1024 + 1)))
            try:
                data = sock.recv(1)
            except (ConnectionResetError, ConnectionAbortedError):
                return
            except socket.timeout:
                self.fail('server did not reject oversized fragment within 2 seconds')
            self.assertEqual(data, b'', 'expected oversized fragment to be rejected')

    def test_06_disconnect_mid_message_cpu(self):
        # Measure a baseline so earlier broken probes do not masquerade as this one.
        start = cpu_seconds(PID)
        time.sleep(1.0)
        baseline = cpu_seconds(PID) - start
        with self.connect() as sock:
            sock.sendall(RECORD[:12])
            time.sleep(0.2)
        time.sleep(0.3)
        start = cpu_seconds(PID)
        time.sleep(2.0)
        elapsed_cpu = cpu_seconds(PID) - start
        self.assertLess(elapsed_cpu / 2.0 - baseline, 0.75,
                        f'additional CPU {100 * (elapsed_cpu / 2.0 - baseline):.0f}% of one core after disconnect')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--pid', type=int, required=True, help='PID of the disposable test server')
    parser.add_argument('--port', type=int, default=111)
    parser.add_argument('--case', required=True, choices=[
        'test_01_complete_null', 'test_02_tcp_chunks', 'test_03_partial_marker',
        'test_04_multiple_rpc_fragments', 'test_05_oversized_fragment',
        'test_06_disconnect_mid_message_cpu'])
    args = parser.parse_args()
    PORT = args.port
    output = subprocess.check_output(['netstat', '-ano', '-p', 'tcp'], text=True)
    listeners = [line.split() for line in output.splitlines()]
    if not any(len(row) >= 5 and row[1] == f'127.0.0.1:{PORT}' and
               row[3] == 'LISTENING' and row[4] == str(args.pid) for row in listeners):
        parser.error('test PID does not own the localhost listener')
    PID = args.pid
    unittest.main(argv=[__file__, 'RpcTcpTests.' + args.case], verbosity=2)
