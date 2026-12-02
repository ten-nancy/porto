#!/usr/bin/python3

import os
from pathlib import Path
import shlex
import socket
import tempfile
import time

import porto
from test_common import ExpectEq, ExpectNe, RunContainer


helper = str(Path.cwd() / 'fuse-helper')


def namespace(ct, kind):
    return os.readlink('/proc/{}/ns/{}'.format(ct['root_pid'], kind))


def network_command(port):
    return 'python3 -c ' + shlex.quote(
        "import socket; s = socket.create_connection(('::1', {}), 5); "
        "s.sendall(b'?'); assert s.recv(1) == b'!'; s.close()".format(port))


def exchange(listener):
    with listener.accept()[0] as peer:
        peer.settimeout(5)
        ExpectEq(peer.recv(1), b'?')
        peer.sendall(b'!')


def wait_ready(ct):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if 'ready' in ct['stdout'].splitlines():
            return
        if ct['state'] == 'dead':
            raise AssertionError(ct['stderr'])
        time.sleep(0.02)
    raise AssertionError('FUSE backend did not become ready: ' + ct['stderr'])


def private_files(ct):
    root = Path('/proc/{}/root/etc'.format(ct['root_pid']))
    return {name: (root / name).read_text() for name in ['resolv.conf', 'hosts', 'hostname']}


def test_tasklet_network(explicit_userns=False):
    conn = porto.Connection(timeout=15)
    name = 'fuse-network-{}'.format(os.getpid())
    with tempfile.TemporaryDirectory(prefix='porto-fuse-network-') as workspace:
        workspace = os.path.realpath(workspace)
        os.chown(workspace, 65534, 65534)
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as listener:
            listener.bind(('::1', 0))
            listener.listen(2)
            listener.settimeout(10)
            # Tasklets use a root owner and nonroot host credentials mapped to userns root.
            with RunContainer(conn, name, isolate=True, net='inherited',
                              resolv_conf='nameserver 2a02:6b8:0:3400::5005\nnameserver 2a02:6b8:0:3400::5005',
                              etc_hosts='127.0.0.1 parent', hostname='fuse-parent',
                              user='65534', group='65534') as fs:
                ExpectEq(fs['state'], 'meta')
                ExpectEq(fs['owner_user'], 'root')
                parent_files = private_files(fs)
                resolv_conf = 'nameserver 2a02:6b8:0:3400::5005\nnameserver 2a02:6b8:0:3400::5005\noptions timeout:2 attempts:3'
                with RunContainer(conn, name + '/arc', isolate=True, net='inherited',
                                  user='65534', group='65534', enable_fuse=True,
                                  resolv_conf=resolv_conf, etc_hosts='127.0.0.1 child', hostname='fuse-child',
                                  **({'userns': True} if explicit_userns else {}),
                                  command='sh -ec ' + shlex.quote(
                                      network_command(listener.getsockname()[1]) + '; exec ' +
                                      shlex.quote(helper) + ' normal ' + shlex.quote(workspace + '/mount'))) as backend:
                    ExpectEq(private_files(backend), {'resolv.conf': resolv_conf,
                                                      'hosts': '127.0.0.1 child',
                                                      'hostname': 'fuse-child\n'})
                    ExpectEq(private_files(fs), parent_files)
                    ExpectEq(backend['userns'], True)
                    ExpectNe(namespace(backend, 'user'), namespace(fs, 'user'))
                    ExpectEq(namespace(backend, 'net'), namespace(fs, 'net'))
                    exchange(listener)
                    wait_ready(backend)
                    # The consumer starts after the backend mounted FUSE in its payload namespace.
                    with RunContainer(conn, name + '/arc/tasklet', isolate=False, net='inherited',
                                      user='65534', group='65534',
                                      command='sh -ec ' + shlex.quote(
                                          network_command(listener.getsockname()[1]) + '; grep -q ' +
                                          shlex.quote(' ' + workspace + '/mount .* - fuse porto-test-fuse ') +
                                          " /proc/self/mountinfo; stat -c '%F' " +
                                          shlex.quote(workspace + '/mount'))) as consumer:
                        ExpectEq(namespace(consumer, 'user'), namespace(backend, 'user'))
                        ExpectEq(namespace(consumer, 'net'), namespace(backend, 'net'))
                        exchange(listener)
                        consumer.WaitContainer(timeout=10)
                        ExpectEq(consumer['exit_code'], '0')
                        ExpectEq(consumer['stdout'].strip(), 'directory')
                        ExpectEq(consumer['stderr'], '')


if __name__ == '__main__':
    test_tasklet_network()
    test_tasklet_network(explicit_userns=True)
