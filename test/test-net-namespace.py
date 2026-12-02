import contextlib
import os
import subprocess

import porto
from test_common import CreateContainer, ExpectEq, ExpectException, ExpectIn, ExpectNe, GetUseCgroup2, RunContainer


conn = porto.Connection(timeout=30)


def CheckNetwork(source, net, name='net-test/check'):
    with RunContainer(conn, name, net=net, user=source['user'], group=source['group'], wait=10,
                      command="sh -ec 'readlink /proc/self/ns/net; "
                              "test -d /sys/class/net/porto-test; "
                              "grep -q porto-test: /proc/net/dev'") as ct:
        ExpectEq(ct['stdout'].strip(), os.readlink('/proc/{}/ns/net'.format(source['root_pid'])))
        ExpectEq(ct['exit_code'], '0')
        ExpectEq(ct['stderr'], '')


def CheckTasklessMeta(source):
    memory_knob = 'memory.max' if GetUseCgroup2() else 'memory.limit_in_bytes'
    with CreateContainer(conn, source.name + '/shared') as shared:
        for key, value in dict(isolate=False, net='inherited',
                               user=source['user'], group=source['group']).items():
            shared.SetProperty(key, value)
        for limit in [64 << 20, 96 << 20]:
            shared.SetProperty('memory_limit', limit)
            shared.Start()
            ExpectEq(shared['state'], 'meta')
            ExpectException(shared.GetProperty, porto.exceptions.InvalidState, 'root_pid')
            ExpectEq(shared['process_count'], '0')
            ExpectEq(int(shared[memory_knob]), limit)
            CheckNetwork(source, 'inherited', shared.name + '/check')
            shared.Stop()


def CheckMountMeta(source):
    with RunContainer(conn, source.name + '/mounted', isolate=False, net='inherited',
                      user=source['user'], group=source['group'], bind='/etc /etc ro') as mounted:
        ExpectNe(mounted['root_pid'], source['root_pid'])
        ExpectNe(mounted['process_count'], '0')
        ExpectNe(os.readlink('/proc/{}/ns/mnt'.format(mounted['root_pid'])),
                 os.readlink('/proc/{}/ns/mnt'.format(source['root_pid'])))
        with RunContainer(conn, mounted.name + '/mounts', isolate=False, net='inherited',
                          user=source['user'], group=source['group'],
                          command='cat /proc/self/mountinfo', wait=10) as probe:
            ExpectEq(probe['exit_code'], '0')
            mounts = {line.split()[4]: line.split()[5].split(',')
                      for line in probe['stdout'].splitlines()}
            ExpectIn('ro', mounts['/etc'])
        CheckNetwork(source, 'inherited', mounted.name + '/check')


def test_network(userns):
    with contextlib.ExitStack() as cleanup:
        parent = cleanup.enter_context(RunContainer(conn, 'net-test', net='none', userns=userns,
                                                    user='porto-alice', group='porto-alice'))
        source = cleanup.enter_context(RunContainer(conn, 'net-test/source', net='none',
                                                    user='porto-alice' if userns else 'root',
                                                    group='porto-alice' if userns else 'root'))
        ExpectNe(os.readlink('/proc/{}/ns/net'.format(parent['root_pid'])),
                 os.readlink('/proc/{}/ns/net'.format(source['root_pid'])))

        name = 'porto-net-test-{}'.format(os.getpid())
        subprocess.check_call(['ip', 'netns', 'attach', name, source['root_pid']])
        cleanup.callback(subprocess.check_call, ['ip', 'netns', 'delete', name])
        subprocess.check_call(['ip', '-n', name, 'link', 'add', 'porto-test', 'type', 'dummy'])

        CheckNetwork(source, 'container ' + source.name)
        CheckNetwork(source, 'netns ' + name)
        CheckNetwork(source, 'inherited', 'net-test/source/check')
        CheckTasklessMeta(source)
        CheckMountMeta(source)

        if not userns:
            try:
                with RunContainer(conn, 'net-test/fail', net='netns ' + name,
                                  user='root', group='root',
                                  sysctl='net.ipv4.ip_local_port_range: 2 1'):
                    assert False, 'Started with an invalid network sysctl value'
            except porto.exceptions.Unknown as error:
                ExpectIn('Cannot write /proc/sys/net/ipv4/ip_local_port_range', str(error))
                ExpectIn('Invalid argument', str(error))
            CheckNetwork(source, 'netns ' + name)


def test_network_ownership(userns):
    with contextlib.ExitStack() as cleanup:
        parent = cleanup.enter_context(RunContainer(conn, 'net-userns', userns=True, net='none',
                                                    user='porto-alice', group='porto-alice'))
        source = cleanup.enter_context(RunContainer(conn, 'net-other', userns=userns, net='none',
                                                    user='porto-alice', group='porto-alice'))
        name = 'porto-net-owner-test-{}'.format(os.getpid())
        subprocess.check_call(['ip', 'netns', 'attach', name, source['root_pid']])
        cleanup.callback(subprocess.check_call, ['ip', 'netns', 'delete', name])

        for net in ['container ' + source.name, 'netns ' + name]:
            ExpectException(conn.Run, porto.exceptions.InvalidValue, 'net-new-userns',
                            userns=True, net=net, user='porto-alice', group='porto-alice')
            for isolate in [False, True]:
                with RunContainer(conn, 'net-userns/child', isolate=isolate, net=net,
                                  user='porto-alice', group='porto-alice', wait=10,
                                  command='sh -ec "readlink /proc/self/ns/net; readlink /proc/self/ns/user"') as child:
                    ExpectEq(child['exit_code'], '0')
                    ExpectEq(child['stderr'], '')
                    ExpectEq(child['stdout'].splitlines(),
                             [os.readlink('/proc/{}/ns/net'.format(source['root_pid'])),
                              os.readlink('/proc/{}/ns/user'.format(parent['root_pid']))])


if __name__ == '__main__':
    for userns in [False, True]:
        test_network(userns)
        test_network_ownership(userns)
