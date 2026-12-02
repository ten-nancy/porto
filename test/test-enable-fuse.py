#!/usr/bin/python3

import errno
import grp
from concurrent.futures import ThreadPoolExecutor, TimeoutError
import os
import pwd
from pathlib import Path
import shlex
import signal
import stat
import time

import porto
from porto import rpc_pb2
from test_common import CreateContainer, ExpectEq, ExpectException, RunContainer


conn = porto.Connection(timeout=10)
helper = str(Path.cwd() / 'fuse-helper')


def test_property():
    with CreateContainer(conn, 'fuse-property') as ct:
        ExpectEq(ct['enable_fuse'], False)
        for enabled in [True, False]:
            ct['enable_fuse'] = enabled
            ExpectEq(ct['enable_fuse'], enabled)
            ExpectEq(ct.Dump().spec.enable_fuse, enabled)
        for enabled in [True, False]:
            ct.LoadSpec(rpc_pb2.TContainerSpec(enable_fuse=enabled))
            ExpectEq(ct['enable_fuse'], enabled)
            ExpectEq(ct.Dump().spec.enable_fuse, enabled)
        ct['virt_mode'] = 'fuse'
        ExpectEq(ct['virt_mode'], 'app')
        ExpectEq(ct['enable_fuse'], True)
        ct['enable_fuse'] = False
        ct.LoadSpec(rpc_pb2.TContainerSpec(virt_mode='fuse'))
        ExpectEq(ct.Dump().spec.virt_mode, 'app')
        ExpectEq(ct.Dump().spec.enable_fuse, True)


def check_device(ct, present):
    path = Path('/proc/{}/root/dev/fuse'.format(ct['root_pid']))
    ExpectEq(path.exists(), present)
    if present:
        device = path.stat()
        ExpectEq(stat.S_ISCHR(device.st_mode), True)
        ExpectEq(device.st_rdev, os.makedev(10, 229))
    with RunContainer(conn, ct.name + '/check-fuse',
                      command='python3 -c ' + shlex.quote('import os; os.close(os.open("/dev/fuse", os.O_RDWR))'),
                      user=ct['user'], group=ct['group']) as probe:
        probe.WaitContainer(timeout=5)
        ExpectEq(probe['exit_code'] == '0', present)


def test_devices(explicit):
    with RunContainer(conn, 'fuse-devices', enable_fuse=True, net='none',
                      user='porto-alice', group='porto-alice', devices_explicit=False,
                      devices='/dev/fuse rw' if explicit else '') as ct:
        ExpectEq(ct['userns'], True)
        check_device(ct, True)
        ct.Stop(timeout=0)
        ct['enable_fuse'] = False
        ct.Start()
        check_device(ct, explicit)


def test_userns():
    with RunContainer(conn, 'fuse-optout', enable_fuse=True, userns=False, net='none',
                      user='porto-alice', group='porto-alice') as ct:
        ExpectEq(ct['userns'], False)
        ExpectEq(os.stat('/proc/{}/ns/user'.format(ct['root_pid'])).st_ino,
                 os.stat('/proc/self/ns/user').st_ino)
        check_device(ct, True)


def test_userns_credentials():
    credentials = [('root', 'root'), ('root', 'porto-alice'),
                   ('porto-alice', 'root'), ('porto-alice', 'porto-alice')]
    for user, group in credentials:
        with RunContainer(conn, 'fuse-userns-credentials', enable_fuse=True, net='none',
                          user=user, group=group) as ct:
            ExpectEq(ct['userns'], True)
            check_device(ct, True)
            for child_user, child_group in credentials:
                if (child_user == 'root' and user != 'root') or (child_group == 'root' and group != 'root'):
                    ExpectException(conn.Run, porto.exceptions.Permission, ct.name + '/probe',
                                    command='true', user=child_user, group=child_group)
                    continue
                with RunContainer(conn, ct.name + '/probe', command="sh -ec 'id -u; id -g'",
                                  user=child_user, group=child_group) as probe:
                    probe.WaitContainer(timeout=5)
                    ExpectEq(probe['exit_code'], '0')
                    ExpectEq(probe['stdout'].split(),
                             ['0' if child_user == user else str(pwd.getpwnam(child_user).pw_uid),
                              '0' if child_group == group else str(grp.getgrnam(child_group).gr_gid)])

            with RunContainer(conn, ct.name + '/middle', user='porto-alice', group='porto-alice'):
                with RunContainer(conn, ct.name + '/middle/probe', command="sh -ec 'id -u; id -g'",
                                  user=user, group=group) as probe:
                    probe.WaitContainer(timeout=5)
                    ExpectEq(probe['exit_code'], '0')
                    ExpectEq(probe['stdout'].split(), ['0', '0'])
            ExpectException(conn.Run, porto.exceptions.InvalidValue, ct.name + '/nested',
                            userns=True, user=user, group=group)


def fuse_connection(pid):
    for task in Path('/proc/{}/task'.format(pid)).glob('*'):
        try:
            lines = (task / 'mountinfo').read_text().splitlines()
        except OSError as error:
            if error.errno in (errno.ENOENT, errno.EINVAL):
                continue
            raise
        for line in lines:
            fields = line.split()
            separator = fields.index('-')
            if fields[4] == '/run/porto-fuse-test' and fields[separator + 2] == 'porto-test-fuse':
                return Path('/sys/fs/fuse/connections') / fields[2].split(':')[1]
    return None


def wait_fuse(ct):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        connection = fuse_connection(ct['root_pid'])
        if connection is not None:
            return open(connection / 'abort', 'wb', buffering=0)
        if ct['state'] == 'dead':
            raise AssertionError(ct['stderr'])
        time.sleep(0.02)
    raise AssertionError('FUSE mount did not appear: ' + ct['stderr'])


def wait_output(ct, line, count=1):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if ct['stdout'].splitlines().count(line) >= count:
            return
        if ct['state'] == 'dead':
            raise AssertionError(ct['stderr'])
        time.sleep(0.02)
    raise AssertionError('FUSE helper did not report {}: {}'.format(line, ct['stderr']))


def test_teardown(mode):
    with RunContainer(conn, 'fuse-' + mode, enable_fuse=True, net='none',
                      user='porto-alice', group='porto-alice',
                      command=shlex.quote(helper) + ' ' + mode) as ct:
        with wait_fuse(ct) as abort:
            try:
                wait_output(ct, 'ready')
                started = time.monotonic()
                ct.Stop(timeout=0)
                ExpectEq(time.monotonic() - started < 10, True)
                ExpectEq(ct['state'], 'stopped')
                ExpectEq(Path(abort.name).parent.exists(), False)
            finally:
                # This descriptor names only the connection created by this fixture.
                abort.write(b'1')


def hold_request(backend, consumer):
    sequence = backend['stdout'].splitlines().count('held') + 1
    os.kill(int(backend['root_pid']), signal.SIGUSR1)
    wait_output(backend, 'armed', sequence)
    os.kill(int(consumer['root_pid']), signal.SIGUSR1)
    wait_output(backend, 'held', sequence)


def wait_kill_pending(pid):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        status = dict(line.split(':', 1) for line in Path('/proc/{}/status'.format(pid)).read_text().splitlines())
        pending = int(status['SigPnd'], 16) | int(status['ShdPnd'], 16)
        if pending & (1 << (signal.SIGKILL - 1)):
            return
        time.sleep(0.02)
    raise AssertionError('Consumer did not receive SIGKILL')


def stop_consumer(backend, consumer, connection):
    pid = consumer['root_pid']
    backend_pid = int(backend['root_pid'])
    with ThreadPoolExecutor(max_workers=1) as executor:
        stopped = executor.submit(porto.Connection(timeout=10).Stop, consumer.name, 0)
        try:
            wait_kill_pending(pid)
            ExpectException(stopped.result, TimeoutError, timeout=0.2)
            ExpectEq(int((connection / 'waiting').read_text()) > 0, True)
        finally:
            os.kill(backend_pid, signal.SIGUSR2)
        stopped.result(timeout=10)
    ExpectEq(consumer['state'], 'stopped')
    ExpectEq(backend['state'], 'running')
    wait_output(backend, 'released')


def test_shared_connection():
    with RunContainer(conn, 'fuse-backend', enable_fuse=True, userns=False,
                      command=shlex.quote(helper) + ' normal') as backend:
        with wait_fuse(backend) as abort:
            try:
                wait_output(backend, 'ready')
                source = '/proc/{}/root/run/porto-fuse-test'.format(backend['root_pid'])
                for stop_backend in [False, True]:
                    with RunContainer(conn, 'fuse-consumer-' + str(stop_backend), enable_fuse=True,
                                      userns=False, isolate=False,
                                      command=shlex.quote(helper) + ' consumer ' + shlex.quote(source)) as consumer:
                        try:
                            wait_output(consumer, 'ready')
                            hold_request(backend, consumer)
                            if stop_backend:
                                backend.Stop(timeout=0)
                                wait_output(consumer, 'disconnected')
                                ExpectEq(consumer['state'], 'running')
                            else:
                                stop_consumer(backend, consumer, Path(abort.name).parent)
                        except BaseException:
                            abort.write(b'1')
                            raise
            finally:
                abort.write(b'1')


def test_descendant_backend():
    with RunContainer(conn, 'fuse-managed', enable_fuse=True, userns=False) as parent:
        with RunContainer(conn, 'fuse-managed/backend', enable_fuse=False, userns=False,
                          command=shlex.quote(helper) + ' hang') as backend:
            with wait_fuse(backend) as abort:
                try:
                    wait_output(backend, 'ready')
                    parent.Stop(timeout=0)
                    ExpectEq(parent['state'], 'stopped')
                    ExpectEq(backend['state'], 'stopped')
                    ExpectEq(Path(abort.name).parent.exists(), False)
                finally:
                    abort.write(b'1')


def test_backend_with_consumer_child():
    with RunContainer(conn, 'fuse-backend', enable_fuse=True, userns=False,
                      command=shlex.quote(helper) + ' normal') as backend:
        with wait_fuse(backend) as abort:
            try:
                wait_output(backend, 'ready')
                with RunContainer(conn, 'fuse-backend/consumer', userns=False,
                                  bind='/run/porto-fuse-test /run/shared-fuse ro',
                                  command=shlex.quote(helper) + ' consumer /run/shared-fuse') as consumer:
                    try:
                        wait_output(consumer, 'ready')
                        hold_request(backend, consumer)
                        backend.Stop(timeout=0)
                        ExpectEq(backend['state'], 'stopped')
                        ExpectEq(consumer['state'], 'stopped')
                        ExpectEq(Path(abort.name).parent.exists(), False)
                    finally:
                        abort.write(b'1')
            finally:
                abort.write(b'1')


if __name__ == '__main__':
    test_property()
    for explicit in [False, True]:
        test_devices(explicit)
    test_userns()
    test_userns_credentials()
    for mode in ['normal', 'hang']:
        test_teardown(mode)
    test_shared_connection()
    test_descendant_backend()
    test_backend_with_consumer_child()
