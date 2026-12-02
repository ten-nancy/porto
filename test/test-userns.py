import porto
from test_common import *

import contextlib
import os
import pwd
import grp
import resource
import shlex
import subprocess

conn = porto.Connection(timeout=30)


def SwitchTo(as_user):
    # credentials of client are taken at connect
    conn.Disconnect()
    AsRoot()
    as_user()


def Exec(name, command, timeout=15, **kwargs):
    with RunContainer(conn, name, command=command, **kwargs) as ct:
        ct.WaitContainer(timeout=timeout)
        return ct['exit_code'], ct['stdout'], ct['stderr']


def ExecOk(name, command, **kwargs):
    code, out, err = Exec(name, command, **kwargs)
    assert code == '0', '{}: {}'.format(command, err)
    return out


def Mounts(name, **kwargs):
    """mount point -> (options, fs type) inside container, top mount wins"""
    mounts = {}
    for line in ExecOk(name, 'cat /proc/self/mountinfo', **kwargs).splitlines():
        fields = line.split()
        sep = fields.index('-')
        mounts[fields[4]] = (fields[5].split(','), fields[sep + 1])
    return mounts


def test_validation(cleanup):
    SwitchTo(AsRoot)
    alice = {'user': 'porto-alice', 'group': 'porto-alice'}

    # Explicit host networking is still forbidden for a new user namespace.
    # ExpectException(conn.Run, porto.exceptions.InvalidValue, 'a', userns=True, net='host', **alice)

    # host root is not mapped into userns
    ExpectException(conn.Run, porto.exceptions.InvalidValue, 'a', userns=True, net='none', user='root')
    ExpectException(conn.Run, porto.exceptions.InvalidValue, 'a', userns=True, net='none',
                    user='porto-alice', group='root')

    # nested userns: rejected by property
    with CreateContainer(conn, 'a') as a:
        a.SetProperty('userns', True)
        with CreateContainer(conn, 'a/b') as b:
            ExpectException(b.SetProperty, porto.exceptions.InvalidValue, 'userns', True)

    # nested userns: parent got userns after child, rejected at start
    with CreateContainer(conn, 'a') as a:
        with CreateContainer(conn, 'a/b') as b:
            b.SetProperty('userns', True)
            b.SetProperty('command', 'true')
            a.SetProperty('userns', True)
            a.SetProperty('net', 'none')
            a.SetProperty('user', 'porto-alice')
            a.SetProperty('group', 'porto-alice')
            a.Start()
            ExpectException(b.Start, porto.exceptions.InvalidValue)

    # host root credentials are not mapped into a user namespace
    with RunContainer(conn, 'a', userns=True, net='none', **alice):
        ExpectException(conn.Run, porto.exceptions.Permission, 'a/b', command='true')

        # A host client must use host credentials, even for a target inside userns.
        for user in ['root', '0']:
            ExpectException(conn.Run, porto.exceptions.Permission, 'a/b',
                            command='true', user=user, group=user)
        with RunContainer(conn, 'a/b', command='id -u', **alice) as b:
            b.WaitContainer(timeout=15)
            ExpectEq(b['exit_code'], '0')
            ExpectEq(b['stdout'].strip(), '0')
            ExpectEq(b['user'], 'porto-alice')
            ExpectEq(b['group'], 'porto-alice')

    # sysfs shows own network namespace
    with RunContainer(conn, 'a', userns=True, isolate=True, net='L3 veth', **alice):
        ExpectEq(ExecOk('a/b', 'ls /sys/class/net', **alice).split(), ['lo', 'veth'])


def test_client_credentials(cleanup):
    SwitchTo(AsRoot)
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble'],
                                             user='porto-alice', group='porto-bob'))
    foo = cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, userns=True, net='none',
                                             user='porto-alice', group='porto-bob', enable_porto=True,
                                             bind='{} /portoctl ro'.format(portoctl)))
    ExpectEq(foo['user'], 'porto-alice')
    ExpectEq(foo['group'], 'porto-bob')
    script = """
        /portoctl get self user
        /portoctl get self group
        /portoctl get /porto/foo user
        /portoctl get /porto/foo group
        for id in root 0; do
            /portoctl exec -T self/child user="$id" group="$id" virt_mode=job isolate=false \
                "command=sh -c 'id -u; id -g'"
        done
    """
    for user in ['porto-alice', 'porto-bob']:
        out = ExecOk('foo/client', 'sh -ec ' + shlex.quote(script), isolate=False,
                     user=user, group='porto-bob', enable_porto=True)
        ExpectEq(out.split(), ['root' if user == 'porto-alice' else user,
                               'root', 'root', 'root', '0', '0', '0', '0'])


def test_task_credentials(cleanup):
    SwitchTo(AsRoot)
    cleanup.enter_context(RunContainer(conn, 'userns-task-cred', root='/', userns=True, net='none',
                                      user='porto-alice', group='porto-bob', enable_porto=True))
    script = """
import sys
import porto
from porto import rpc_pb2

ct = porto.Connection(timeout=30).Create('self/child')
try:
    ct['virt_mode'] = 'job'
    ct['isolate'] = False
    ct['command'] = "sh -ec 'id -u; id -g'"
    if sys.argv[1] == 'user-group':
        ct['user'] = 'root'
        ct['group'] = 'root'
    elif sys.argv[1] == 'task-cred':
        ct['task_cred'] = 'root'
    else:
        spec = rpc_pb2.TContainerSpec()
        spec.task_cred.uid = 0
        spec.task_cred.gid = 0
        ct.LoadSpec(spec)
    assert (ct['user'], ct['group']) == ('root', 'root'), (ct['user'], ct['group'])
    cred = ct['task_cred'].split()
    assert cred[:2] == ['0', '0'], cred
    spec = ct.Dump().spec
    assert (spec.task_cred.uid, spec.task_cred.gid) == (0, 0), spec.task_cred
    assert (spec.task_cred.user, spec.task_cred.group) == ('root', 'root'), spec.task_cred
    ct.Start()
    ct.WaitContainer(timeout=15)
    assert ct['exit_code'] == '0', ct['stderr']
    assert ct['stdout'].split() == ['0', '0'], ct['stdout']
finally:
    ct.Destroy()
"""
    failures = []
    for method in ['user-group', 'task-cred', 'spec']:
        code, out, err = Exec('userns-task-cred/client', 'python3 -c ' + shlex.quote(script) + ' ' + method,
                             isolate=False, user='porto-alice', group='porto-bob', enable_porto=True)
        if code != '0':
            failures.append((method, code, out, err))
    ExpectEq(failures, [])


def test_porto_socket(cleanup):
    SwitchTo(AsRoot)
    cleanup.enter_context(RunContainer(conn, 'userns-socket', root='/', userns=True, net='none',
                                      user='porto-alice', group='porto-alice', enable_porto=True))
    command = ('{} exec -T self/child user=root group=root virt_mode=job isolate=false '
               '"command=id -u"').format(shlex.quote(portoctl))
    out = ExecOk('userns-socket/client', command, isolate=False,
                 user='porto-alice', group='porto-alice', enable_porto=True)
    ExpectEq(out.strip(), '0')


def test_child_users(cleanup):
    SwitchTo(AsRoot)
    with RunContainer(conn, 'a', userns=True, net='none', user='porto-alice', group='porto-alice'):
        ExpectException(conn.Run, porto.exceptions.Permission, 'a/b', command='true',
                        user='0', group='65534')
        ExpectException(conn.Run, porto.exceptions.Permission, 'a/b', command='true',
                        user='nobody', group='0')
        for user in ['nobody', 'porto-bob']:
            uid = pwd.getpwnam(user).pw_uid
            gid = pwd.getpwnam(user).pw_gid
            for isolate in [False, True]:
                with RunContainer(conn, 'a/b', user=user, group=str(gid), isolate=isolate,
                                  command="sh -c 'id -u; id -g'") as b:
                    b.WaitContainer(timeout=15)
                    ExpectEq(b['exit_code'], '0')
                    ExpectEq(b['stdout'].split(), [str(uid), str(gid)])
                    ExpectEq(b['user'], user)
                    ExpectEq(b['group'], grp.getgrgid(gid).gr_name)


def test_resource_limits(cleanup):
    SwitchTo(AsRoot)
    parent = cleanup.enter_context(RunContainer(
        conn, 'userns-limits', userns=True, net='none',
        user='porto-alice', group='porto-alice', command='sleep 60',
        ulimit='rtprio: 10 20; nofile: 32 64'))
    ExpectEq(resource.prlimit(int(parent['root_pid']), resource.RLIMIT_RTPRIO), (10, 20))
    ExpectEq(resource.prlimit(int(parent['root_pid']), resource.RLIMIT_NOFILE), (32, 64))

    # Portod must also raise hard limits for children inheriting a userns.
    with RunContainer(conn, 'userns-limits/child', isolate=False,
                      user='porto-alice', group='porto-alice', command='sleep 60',
                      ulimit='rtprio: 30 40; nofile: 32 64') as child:
        ExpectEq(resource.prlimit(int(child['root_pid']), resource.RLIMIT_RTPRIO), (30, 40))
        ExpectEq(resource.prlimit(int(child['root_pid']), resource.RLIMIT_NOFILE), (32, 64))


def DaemonWorkerState():
    tasks = '/proc/{}/task'.format(GetPortodPid())
    state = {}
    for tid in os.listdir(tasks):
        thread = tasks + '/' + tid
        with open(thread + '/comm') as comm:
            if not comm.read().startswith('portod-RW'):
                continue
        state[tid] = {path: os.readlink(thread + '/' + path)
                      for path in ['ns/ipc', 'ns/mnt', 'root', 'cwd']}
    Expect(state, 'No daemon RW workers found')
    return state


def test_worker_namespace_restore(cleanup):
    SwitchTo(AsRoot)
    workers = DaemonWorkerState()
    with CreateContainer(conn, 'userns-restore') as ct:
        for key, value in dict(userns=True, net='none', user='porto-alice', group='porto-alice',
                               command='sleep 60', sysctl='fs.mqueue.msg_max: 0').items():
            ct.SetProperty(key, value)
        try:
            ct.Start()
        except porto.exceptions.Unknown as error:
            ExpectIn('write', str(error))
            ExpectIn('Invalid argument', str(error))
        else:
            raise AssertionError('Started with an invalid IPC sysctl value')
        ExpectEq(ct['state'], 'stopped')
        ExpectEq(DaemonWorkerState(), workers)

        ct.SetProperty('sysctl', 'fs.mqueue.msg_max: 11')
        ct.Start()
        ExpectEq(ExecOk('userns-restore/probe', 'cat /proc/sys/fs/mqueue/msg_max',
                        isolate=False, user='porto-alice', group='porto-alice').strip(), '11')
        ExpectEq(DaemonWorkerState(), workers)


def test_ipc_sysctl(cleanup):
    SwitchTo(AsRoot)
    paths = ['/proc/sys/kernel/msgmax', '/proc/sys/fs/mqueue/msg_max']
    host = subprocess.check_output(['cat'] + paths).decode().split()
    command = 'cat ' + ' '.join(paths)
    alice = {'user': 'porto-alice', 'group': 'porto-alice'}

    with RunContainer(conn, 'userns-ipc', userns=True, isolate=True, net='none',
                      sysctl='kernel.msgmax: 4096; fs.mqueue.msg_max: 11', **alice) as parent:
        ExpectEq(ExecOk('userns-ipc/probe', command, isolate=False, **alice).split(), ['4096', '11'])

        with RunContainer(conn, 'userns-ipc/child', isolate=True, net='none',
                          sysctl='kernel.msgmax: 2048; fs.mqueue.msg_max: 12', **alice) as child:
            ExpectEq(os.readlink('/proc/{}/ns/user'.format(parent['root_pid'])),
                     os.readlink('/proc/{}/ns/user'.format(child['root_pid'])))
            ExpectEq(ExecOk('userns-ipc/child/probe', command, isolate=False, **alice).split(),
                     ['2048', '12'])
            ExpectEq(ExecOk('userns-ipc/probe', command, isolate=False, **alice).split(),
                     ['4096', '11'])
            ExpectEq(subprocess.check_output(['cat'] + paths).decode().split(), host)

    ExpectEq(subprocess.check_output(['cat'] + paths).decode().split(), host)


def test_owned_proc_sys(cleanup):
    SwitchTo(AsRoot)
    alice = {'user': 'porto-alice', 'group': 'porto-alice'}
    forward = '/proc/sys/net/ipv4/ip_forward'
    mtu = '/sys/class/net/userns-test/mtu'
    host = subprocess.check_output(['cat', forward, '/sys/class/net/lo/mtu']).decode().split()
    with RunContainer(conn, 'owned-proc-sys', userns=True, isolate=True, net='none', **alice):
        ExecOk('owned-proc-sys/probe',
               'sh -ec ' + shlex.quote(
                   'ip link add userns-test type veth peer name userns-peer; '
                   'echo 1 > ' + forward + '; echo 60000 > ' + mtu),
               isolate=False, net='inherited', **alice)
        ExpectEq(ExecOk('owned-proc-sys/probe', 'cat ' + forward + ' ' + mtu,
                        isolate=False, net='inherited', **alice).split(), ['1', '60000'])
        for isolate, net in [(False, 'inherited'), (True, 'inherited'), (True, 'none')]:
            with RunContainer(conn, 'owned-proc-sys/child', isolate=isolate, net=net, **alice):
                mounts = Mounts('owned-proc-sys/child/probe', isolate=False, net='inherited', **alice)
                ExpectIn('rw', mounts['/proc'][0])
                ExpectIn('rw', mounts['/sys'][0])
                Expect('/proc/sys' not in mounts)

    # A new userns can inherit a network owned by the host userns.
    with RunContainer(conn, 'external-net', userns=True, isolate=True, net='inherited', **alice):
        mounts = Mounts('external-net/probe', isolate=False, net='inherited', **alice)
        ExpectIn('rw', mounts['/proc'][0])
        ExpectIn('ro', mounts['/sys'][0])
        ExpectNe(Exec('external-net/probe', 'mount -o remount,bind,rw /sys',
                      isolate=False, net='inherited', **alice)[0], '0')
    ExpectEq(subprocess.check_output(['cat', forward, '/sys/class/net/lo/mtu']).decode().split(), host)


def test_userns(cleanup):
    SwitchTo(AsAlice)
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))

    foo = cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, isolate=True, userns=True, net='none'))
    with RunContainer(conn, 'foo/cmd', isolate=False, command='ls -l /') as ct:
        ct.WaitContainer(timeout=15)
        print(ct['stdout'])

    # procfs, sysfs and devtmpfs are new instances owned by userns
    mounts = Mounts('foo/cmd', isolate=False)
    ExpectEq(mounts['/proc'][1], 'proc')
    ExpectEq(mounts['/sys'][1], 'sysfs')
    ExpectIn('rw', mounts['/proc'][0])
    ExpectIn('rw', mounts['/sys'][0])
    ExpectIn('nosuid', mounts['/sys'][0])
    ExpectIn('nodev', mounts['/sys'][0])
    ExpectIn('noexec', mounts['/sys'][0])
    ExecOk('foo/cmd', 'mount -o remount,bind,rw /sys', isolate=False)

    ExpectEq(mounts['/dev'][1], 'tmpfs')
    ExpectEq(ExecOk('foo/cmd', 'stat -c %u:%g /dev', isolate=False).strip(), '0:0')
    ExpectEq(ExecOk('foo/cmd', 'ls /sys/class/net', isolate=False).split(), ['lo'])
    ExpectEq(ExecOk('foo/cmd', 'cat /proc/1/comm', isolate=False).strip(), 'portoinit')

    cmd = "sh -c 'mkdir /foo /bar && mount --bind /foo /bar'"
    with RunContainer(conn, 'foo/cmd', isolate=False, command=cmd) as ct:
        ct.WaitContainer(timeout=15)
        assert ct['exit_code'] == '0', ct['stderr']

    foo_vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble'], containers='foo /nested1'))
    bar = cleanup.enter_context(RunContainer(conn, 'foo/bar', root='/nested1', isolate=True))
    with RunContainer(conn, 'foo/bar/cmd', isolate=False, command=cmd) as ct:
        ct.WaitContainer(timeout=15)
        assert ct['exit_code'] == '0', ct['stderr']

    bar_vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble'], containers='foo/bar /nested2'))
    baz = cleanup.enter_context(RunContainer(conn, 'foo/bar/baz', root='/nested2', isolate=True))
    with RunContainer(conn, 'foo/bar/baz/cmd', isolate=False, command=cmd) as ct:
        ct.WaitContainer(timeout=15)
        assert ct['exit_code'] == '0', ct['stderr']


def test_namespace_isolation(cleanup):
    SwitchTo(AsRoot)
    alice = {'user': 'porto-alice', 'group': 'porto-alice'}
    ExpectException(conn.Run, porto.exceptions.InvalidValue, 'userns-parent',
                    userns=True, isolate=False, net='none', **alice)

    # An ordinary isolated parent has protected /proc mounts that the child must replace.
    with RunContainer(conn, 'userns-parent', isolate=True, net='none') as parent:
        with RunContainer(conn, 'userns-parent/child', userns=True, isolate=True, net='none', **alice) as child:
            for namespace in ['user', 'pid', 'mnt', 'net']:
                ExpectNe(os.readlink('/proc/{}/ns/{}'.format(parent['root_pid'], namespace)),
                         os.readlink('/proc/{}/ns/{}'.format(child['root_pid'], namespace)))
            ExpectEq(ExecOk('userns-parent/child/probe', 'cat /proc/1/comm',
                            isolate=False, **alice).strip(), 'portoinit')
            ExpectEq(ExecOk('userns-parent/child/probe', 'ls /sys/class/net',
                            isolate=False, **alice).split(), ['lo'])


def test_pidns_inheritance(cleanup):
    SwitchTo(AsAlice)
    for userns, isolate in [(False, False), (False, True), (True, True)]:
        with RunContainer(conn, 'pidns', userns=userns, net='none', isolate=isolate) as parent:
            with RunContainer(conn, 'pidns/shared', isolate=False):
                with RunContainer(conn, 'pidns/shared/child', isolate=True) as child:
                    ExpectEq(len(ProcStatus(child['root_pid'], 'NSpid').split()),
                             len(ProcStatus(parent['root_pid'], 'NSpid').split()) + 1)
                    ExpectEq(ExecOk('pidns/shared/child/cmd', 'cat /proc/1/comm',
                                    isolate=False).strip(), 'portoinit')


def test_binds(cleanup):
    SwitchTo(AsAlice)
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))

    # without userns: read-only bind is enforced
    src = cleanup.enter_context(CreateVolume(conn))
    binds = '{} /mnt/src ro'.format(src.path)
    mounts = Mounts('a', root=vol.path, bind=binds)
    ExpectIn('ro', mounts['/mnt/src'][0])
    ExpectIn('nodev', mounts['/mnt/src'][0])
    code, _, err = Exec('a', 'touch /mnt/src/x', root=vol.path, bind=binds)
    ExpectNe(code, '0')
    ExpectIn('Read-only file system', err)

    cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, isolate=True, userns=True, net='none'))
    cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble'], containers='foo /nested1'))

    # inside userns: directory, read-only and file binds, targets in /run and /dev
    # new targets are created in volume root: files of layers are owned by unmapped host root
    binds = '/etc /bind_etc ro; /etc/hostname /bind_hostname ro; /tmp /run/x; /tmp /dev/x'
    mounts = Mounts('foo/bar', root='/nested1', isolate=True, bind=binds)
    for target in ['/bind_etc', '/bind_hostname']:
        ExpectIn('ro', mounts[target][0])
    for target in ['/bind_etc', '/bind_hostname', '/run/x', '/dev/x']:
        ExpectIn('nodev', mounts[target][0])
        ExpectIn('nosuid', mounts[target][0])
    ExpectNotIn = lambda x, xs: Expect(x not in xs, '{} in {}'.format(x, xs))
    ExpectNotIn('ro', mounts['/run/x'][0])

    code, _, err = Exec('foo/bar', 'touch /bind_etc/x', root='/nested1', isolate=True, bind=binds)
    ExpectNe(code, '0')
    ExpectIn('Read-only file system', err)
    ExecOk('foo/bar', 'touch /run/x/bind-test', root='/nested1', isolate=True, bind=binds)
    ExecOk('foo/cmd', 'rm /tmp/bind-test', isolate=False)

    # target is resolved inside container root: /var/run -> /run
    mounts = Mounts('foo/bar', root='/nested1', isolate=True, bind='/etc /var/run/zz ro')
    ExpectIn('/run/zz', mounts)
    ExecOk('foo/cmd', 'test ! -e /nested1/run/zz', isolate=False)

    # root_readonly does not affect binds
    binds = '/tmp /tmp'
    mounts = Mounts('foo/bar', root='/nested1', isolate=True, root_readonly=True, bind=binds)
    ExpectIn('ro', mounts['/'][0])
    ExpectNotIn('ro', mounts['/tmp'][0])
    code, _, err = Exec('foo/bar', 'touch /x', root='/nested1', isolate=True, root_readonly=True, bind=binds)
    ExpectNe(code, '0')
    ExpectIn('Read-only file system', err)

    # Clearing the inherited read-only flag must fail, independently of writes.
    code, _, err = Exec('foo/bar', 'mount -o remount,bind,rw /',
                       root='/nested1', isolate=True, root_readonly=True)
    ExpectNe(code, '0')
    code, _, err = Exec('foo/bar', 'mount -o remount,bind,rw /bind_etc',
                       root='/nested1', isolate=True, bind=binds + '; /etc /bind_etc ro')
    ExpectNe(code, '0')

    ExecOk('foo/bar', 'touch /tmp/bind-test', root='/nested1', isolate=True, root_readonly=True, bind=binds)
    ExecOk('foo/cmd', 'rm /tmp/bind-test', isolate=False)

    # Locked unbindable mounts cannot be cloned for the userns handoff.
    ExpectException(conn.Run, porto.exceptions.Unknown, 'foo/bar', root='/nested1',
                    isolate=True, bind='/tmp /unbindable unbindable')


def test_reload(cleanup):
    SwitchTo(AsAlice)
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))
    cleanup.enter_context(RunContainer(conn, 'foo', weak=False, root=vol.path, isolate=True, userns=True,
                                       user='porto-alice', group='porto-alice',
                                       net='none', command='sleep 1000', enable_porto=True,
                                       bind='{} /portoctl ro'.format(portoctl)))
    ExecOk('foo/client', '/portoctl set /porto/foo private saved-from-userns', isolate=False,
           enable_porto=True)

    # Credentials saved by a userns client must still restore as host identities.
    SwitchTo(AsRoot)
    ReloadPortod()
    SwitchTo(AsAlice)

    ExpectEq(conn.GetProperty('foo', 'state'), 'running')
    ExpectEq(conn.GetProperty('foo', 'user'), 'porto-alice')
    ExpectEq(conn.GetProperty('foo', 'group'), 'porto-alice')
    with RunContainer(conn, 'foo/bar', isolate=True, user='porto-alice', group='porto-alice', command='cat /proc/1/comm') as ct:
        ct.WaitContainer(timeout=15)
        ExpectEq(ct['exit_code'], '0')
        # ExpectEq(ct['stdout'].strip(), 'portoinit')
        ExpectEq(ct['user'], 'porto-alice')


def test_device_owners_rollback(cleanup):
    SwitchTo(AsRoot)
    script = """
import sys
import porto
from porto import rpc_pb2

ct = porto.Connection(timeout=30).Find(sys.argv[1])
try:
    if sys.argv[2] == 'set':
        ct.SetProperty('devices', '/dev/zero rw /dev/rollback-node 0600 root root')
    else:
        spec = rpc_pb2.TContainerSpec()
        spec.devices.device.add(device='/dev/zero', access='rw', path='/dev/rollback-node',
                                mode='0600', user='root', group='root')
        ct.LoadSpec(spec)
except porto.exceptions.Busy:
    pass
else:
    raise AssertionError('Device update unexpectedly succeeded')
"""
    failures = []
    for method in ['set', 'load']:
        ct = cleanup.enter_context(RunContainer(
            conn, 'userns-device-rollback-' + method, root='/', userns=True, net='none',
            user='porto-alice', group='porto-alice', command='sleep 60', enable_porto=True,
            devices='/dev/null rw /dev/rollback-node 0600 root root'))
        before = ct['devices']
        # The null/zero mismatch fails installation after the new specification was accepted.
        ExecOk(ct.name + '/client', 'python3 -c ' + shlex.quote(script) + ' /porto/' + ct.name + ' ' + method,
               isolate=False, user='porto-alice', group='porto-alice', enable_porto=True)
        st = os.stat('/proc/{}/root/dev/rollback-node'.format(ct['root_pid']))
        ExpectEq((st.st_uid, st.st_gid, st.st_rdev), (0, 0, os.makedev(1, 3)))
        if ct['devices'] != before:
            failures.append((method, before, ct['devices']))
    ExpectEq(failures, [])


def test_device_owners_reload(cleanup):
    SwitchTo(AsRoot)
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble'],
                                             user='porto-alice', group='porto-alice'))
    expected_devices = {}
    for owner in ['porto-alice', 'root']:
        name = 'device-reload-' + owner
        ct = cleanup.enter_context(RunContainer(
            conn, name, weak=False, root=vol.path, isolate=True, userns=True,
            user='porto-alice', group='porto-alice', net='none', command='sleep 1000',
            enable_porto=True, bind='{} /portoctl ro'.format(portoctl),
            devices='/dev/null rw /dev/reload-null 0600 {} {}'.format(owner, owner)))
        expected_devices[name] = ct['devices']
        # Save from userns, where Alice maps to root and host root is unmapped.
        ExecOk(name + '/client', '/portoctl set {} private saved-from-userns'.format(name),
               isolate=False, user='porto-alice', group='porto-alice', enable_porto=True)
        ExpectEq(ct['private'], 'saved-from-userns')

    ReloadPortod()
    for name, expected in expected_devices.items():
        ct = conn.Find(name)
        ExpectEq(ct['state'], 'running')
        # Existing nodes can survive reload even when their saved specification is wrong.
        ExpectEq(ct['devices'], expected)


def test_run_bind(cleanup):
    SwitchTo(AsRoot)
    for userns in [False, True]:
        cred = {'user': 'porto-alice', 'group': 'porto-alice'} if userns else {}
        with RunContainer(conn, 'foo', isolate=True, userns=userns, net='none', **cred):
            ExecOk('foo/cmd', 'sh -ec ' + shlex.quote(
                'mkdir -p /run/bind-tree/sub; '
                'mount -t tmpfs tmpfs /run/bind-tree/sub; '
                'printf "file\n" > /run/foo; '
                'printf "nested\n" > /run/bind-tree/sub/data'), isolate=False, **cred)
            with RunContainer(conn, 'foo/bar', isolate=True,
                              bind='/run/foo /run/foo; /run/bind-tree /run/bind-tree rec', **cred):
                ExpectEq(ExecOk('foo/bar/cmd', 'cat /run/foo /run/bind-tree/sub/data',
                                isolate=False, **cred).split(), ['file', 'nested'])
                ExpectEq(ExecOk('foo/cmd', 'cat /run/foo /run/bind-tree/sub/data',
                                isolate=False, **cred).split(), ['file', 'nested'])


def test_resolv_conf_inheritance(cleanup):
    SwitchTo(AsRoot)
    resolv_conf = 'nameserver 2a02:6b8::1:1'
    cleanup.enter_context(RunContainer(conn, 'userns-resolv-conf', resolv_conf=resolv_conf))
    cleanup.enter_context(RunContainer(conn, 'userns-resolv-conf/child', userns=True,
                                      user='porto-alice', group='porto-alice'))
    out = ExecOk('userns-resolv-conf/child/cmd', 'cat /etc/resolv.conf', isolate=False,
                 user='porto-alice', group='porto-alice')
    ExpectEq(out, resolv_conf)


def CgroupMounts(ct):
    mounts = {}
    with open('/proc/{}/mountinfo'.format(ct['root_pid'])) as mountinfo:
        for line in mountinfo:
            fields = line.split()
            fs_type = fields[fields.index('-') + 1]
            if fs_type in ('cgroup', 'cgroup2'):
                mounts[fields[4]] = (fields[5].split(','), fs_type)
    ExpectEq(mounts['/sys/fs/cgroup/unified'][1], 'cgroup2')
    return mounts


def CheckCgroupCommands(name, paths, script):
    ct = conn.Find(name.rsplit('/', 1)[0])
    failures = []
    for path in paths:
        command = 'sh -ec {} -- {}'.format(shlex.quote(script), shlex.quote(path))
        code, out, err = Exec(name, command, isolate=False, virt_mode='job',
                              user=ct['user'], group=ct['group'])
        if code != '0':
            failures.append('{}: exit={}\n{}{}'.format(path, code, out, err))
    ExpectEq(failures, [])


def test_cgroupfs_rw_create(cleanup):
    SwitchTo(AsRoot)
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))
    foo = cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, isolate=True,
                                       userns=True, user='porto-alice', group='porto-alice',
                                       net='none', cgroupfs='rw'))
    mounts = CgroupMounts(foo)
    ExpectIn('rw', mounts['/sys/fs/cgroup/unified'][0])
    paths = sorted(path for path, (options, _) in mounts.items() if 'rw' in options)
    CheckCgroupCommands('foo/cmd', paths, """
        cd "$1"
        mkdir userns-test
        mkdir userns-test/nested
        test -f userns-test/cgroup.procs
        test -f userns-test/nested/cgroup.procs
        test -f userns-test/cpuset.cpus && {
            cat cpuset.cpus > userns-test/cpuset.cpus
            cat cpuset.cpus > userns-test/nested/cpuset.cpus
            cat cpuset.mems > userns-test/cpuset.mems
            cat cpuset.mems > userns-test/nested/cpuset.mems
        }

        sh -ec 'echo $$ > userns-test/cgroup.procs && echo $$ > userns-test/nested/cgroup.procs'

        rmdir userns-test/nested userns-test
    """)


def test_cgroupfs_disabled_controller(cleanup):
    SwitchTo(AsRoot)
    path = '/sys/fs/cgroup/net_cls,net_prio'
    before = os.stat(path)
    user = 'porto-bob' if before.st_uid == alice_uid else 'porto-alice'
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))
    foo = cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, isolate=True,
                                       userns=True, user=user, group=user,
                                       net='none', cgroupfs='rw', **{'controllers[net_cls]': False}))
    ExpectEq(foo['controllers[net_cls]'], False)
    mounts = CgroupMounts(foo)
    ExpectIn('ro', mounts[path][0])
    ExpectIn('rw', mounts['/sys/fs/cgroup/freezer'][0])
    ExpectIn('rw', mounts['/sys/fs/cgroup/unified'][0])

    # The exposed hierarchy is the host root; startup must not chown or chmod it.
    mounted = os.stat('/proc/{}/root{}'.format(foo['root_pid'], path))
    after = os.stat(path)
    ExpectEq((mounted.st_dev, mounted.st_ino), (before.st_dev, before.st_ino))
    ExpectEq((after.st_uid, after.st_gid, after.st_mode),
             (before.st_uid, before.st_gid, before.st_mode))

    code, _, err = Exec('foo/cmd', 'mkdir {}/userns-test'.format(path),
                       isolate=False, virt_mode='job', user=user, group=user)
    ExpectNe(code, '0')
    ExpectIn('Read-only file system', err)


def test_cgroup_meta_inheritance(cleanup):
    SwitchTo(AsRoot)
    user = 'porto-alice'
    path = '/sys/fs/cgroup/blkio'
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))
    cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, isolate=True,
                                      userns=True, user=user, group=user,
                                      net='none', cgroupfs='rw'))
    # This container owns a cgroup but shares namespaces without starting a task.
    shared = cleanup.enter_context(RunContainer(conn, 'foo/shared', isolate=False,
                                               user=user, group=user, net='inherited', cgroupfs='rw',
                                               **{'controllers[blkio]': True}))
    child = cleanup.enter_context(RunContainer(conn, 'foo/shared/child', isolate=True,
                                              user=user, group=user, net='none', cgroupfs='rw',
                                              **{'controllers[blkio]': False}))
    ExpectEq(child['controllers[blkio]'], False)
    ExpectIn('rw', CgroupMounts(child)[path][0])
    Expect(os.path.samefile(GetCgroup(shared, 'blkio'),
                           '/proc/{}/root{}'.format(child['root_pid'], path)))
    CheckCgroupCommands('foo/shared/child/cmd', [path], """
        cd "$1"
        mkdir userns-test
        sh -ec 'echo $$ > userns-test/cgroup.procs'
        rmdir userns-test
    """)


def test_cgroup_inheritance(cleanup):
    SwitchTo(AsRoot)
    user = 'porto-alice'
    path = '/sys/fs/cgroup/blkio'
    vol = cleanup.enter_context(CreateVolume(conn, backend='overlay', layers=['ubuntu-noble']))
    foo = cleanup.enter_context(RunContainer(conn, 'foo', root=vol.path, isolate=True,
                                             userns=True, user=user, group=user,
                                             net='none', cgroupfs='rw', **{'controllers[blkio]': True}))

    ExecOk('foo/cmd', 'chmod 770 {}'.format(path), isolate=False, virt_mode='job',
           user=user, group=user)
    for name in ['foo/bar', 'foo/bar/baz']:
        ct = cleanup.enter_context(RunContainer(conn, name, isolate=True, user=user, group=user,
                                                net='none', cgroupfs='rw',
                                                **{'controllers[blkio]': False}))
        ExpectEq(ct['controllers[blkio]'], False)
        ExpectIn('rw', CgroupMounts(ct)[path][0])
        ExpectEq(os.stat('/proc/{}/root{}'.format(ct['root_pid'], path)).st_mode & 0o777, 0o770)
        Expect(os.path.samefile('/proc/{}/root{}'.format(foo['root_pid'], path),
                               '/proc/{}/root{}'.format(ct['root_pid'], path)))
        CheckCgroupCommands(name + '/cmd', [path], """
            cd "$1"
            mkdir userns-test
            sh -ec 'echo $$ > userns-test/cgroup.procs'
            rmdir userns-test
        """)


def test_dev_bind(cleanup):
    ct = cleanup.enter_context(
        RunContainer(conn, "foo", userns=True,
                     user='porto-alice', group='porto-alice',
                     devices='/dev/null rwm /dev/null')
    )

    ExecOk('foo/cmd', 'mkdir /dev/x', user='porto-alice', group='porto-alice', isolate=False)
    ExecOk('foo/cmd', 'file /dev/x', user='porto-alice', group='porto-alice', isolate=False)
    ExecOk('foo/cmd', 'mount --rbind /etc /dev/x', user='porto-alice', group='porto-alice', isolate=False)
    try:
        ExpectException(ct.SetProperty, porto.exceptions.Unknown, 'devices', '/dev/null rwm /dev/x/null')
        ExpectNotExists("/etc/null")
    except AssertionError:
        if os.path.exists("/etc/null"):
            os.unlink("/etc/null")
        raise


if __name__ == '__main__':
    for test in [
            test_validation,
            test_client_credentials,
            # test_task_credentials,
            test_porto_socket,
            test_child_users,
            test_resource_limits,
            test_ipc_sysctl,
            test_owned_proc_sys,
            test_worker_namespace_restore,
            test_userns,
            test_namespace_isolation,
            test_pidns_inheritance,
            test_binds,
            # test_device_owners_rollback, TODO: uncomment
            test_reload,
            test_device_owners_reload,
            test_run_bind,
            test_resolv_conf_inheritance,
            # test_dev_bind,
    ]:
        with contextlib.ExitStack() as cleanup:
            test(cleanup)

    SwitchTo(AsRoot)
    config_name = 'test-userns-cgroupfs'
    config_path = '/etc/portod.conf.d/{}.conf'.format(config_name)
    previous_config = ''
    if os.path.exists(config_path):
        with open(config_path) as config_file:
            previous_config = config_file.read()
    try:
        ConfigurePortod(config_name, """
        container {
            enable_rw_cgroupfs: true
        }
        """)
        for test in [test_cgroupfs_disabled_controller, test_cgroupfs_rw_create,
                     test_cgroup_inheritance, test_cgroup_meta_inheritance]:
            with contextlib.ExitStack() as cleanup:
                test(cleanup)
    finally:
        SwitchTo(AsRoot)
        ConfigurePortod(config_name, previous_config)


# UNCOMMENT this later

# v = conn.CreateVolume(layers=['ubuntu-noble'])

# def CheckUserNs(userns=True, virt_mode='app'):
#     os_mode = virt_mode == 'os'
#     devices = '/dev/fuse rw' if virt_mode != 'job' else ''

#     a = conn.Run('a', userns=userns, user='1044', wait=0, net='L3 veth', devices=devices)
#     b = conn.Run('a/b', user='1044', root=v.path)

#     # check NET_ADMIN
#     # TODO(ovov): without explicit  net='inherited' net becomes none and this does not work
#     c = conn.Run('a/b/c', wait=5, unshare_on_exec=userns, user='1044', devices=devices, net='inherited',
#                  virt_mode=virt_mode, command="bash -c 'ip netns add test && ip netns list'")
#     (ExpectEq if userns else ExpectNe)(c['exit_code'], '0')
#     if not os_mode:
#         ExpectEq('test' if userns else '', c['stdout'].strip())
#     c.Destroy()

#     # check SYS_ADMIN
#     c = conn.Run('a/b/c', wait=5, unshare_on_exec=userns, user='1044', devices=devices, virt_mode=virt_mode, command="bash -c 'mount -t tmpfs tmpfs /tmp && df /tmp | grep -o tmpfs'")
#     (ExpectEq if userns else ExpectNe)(c['exit_code'], '0')
#     if not os_mode:
#         ExpectEq('tmpfs' if userns else '', c['stdout'].strip())
#     c.Destroy()

#     # check devices ownership
#     if devices:
#         c = conn.Run('a/b/c', wait=5, unshare_on_exec=userns, user='1044', devices=devices, virt_mode=virt_mode, command="stat -c '%U %G' /dev/fuse")
#         ExpectEq('0', c['exit_code'])
#         if not os_mode:
#             ExpectEq('root root', c['stdout'].strip())
#         c.Destroy()

#     b.Destroy()
#     a.Destroy()

# CheckUserNs(userns=False)
# CheckUserNs(virt_mode='app')
# CheckUserNs(virt_mode='job')
# CheckUserNs(virt_mode='os')

# conn.UnlinkVolume(v.path)

# a = conn.Run('a', userns=True)
# try:
#     b = conn.Run('a/b', command='bash -c "echo lala > /proc/sys/kernel/core_pattern"', wait=10)
#     ExpectNe(b['exit_code'], '0')
#     ExpectEq(b['stderr'].count('Read-only file system'), 1)
# finally:
#     a.Destroy()
