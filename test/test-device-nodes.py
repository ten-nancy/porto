import os
import stat

import porto
from test_common import (ConfigurePortod, CreateContainer, ExpectEq, ExpectException, RunContainer,
                         alice_uid, alice_gid, bob_uid, bob_gid)


conn = porto.Connection(timeout=30)


def test_paths():
    with CreateContainer(conn, 'device-paths') as ct:
        ExpectException(ct.SetProperty, porto.exceptions.DeviceNotFound, 'devices', '/dev rw')
        for path in ['/tmp/null', '/device/null', 'dev/null', '/dev/../null', '/dev//null']:
            ExpectException(ct.SetProperty, porto.exceptions.InvalidValue,
                            'devices', path + ' rw')
            ExpectException(ct.SetProperty, porto.exceptions.InvalidValue,
                            'devices', '/dev/null rw ' + path)
            ExpectException(ct.SetProperty, porto.exceptions.InvalidValue,
                            'devices', '/dev/porto-missing-device rw? ' + path)


def node_stat(path):
    st = os.lstat(path)
    return stat.S_IMODE(st.st_mode), st.st_uid, st.st_gid, st.st_rdev


def test_nodes(userns):
    with RunContainer(conn, 'device-nodes', root_volume={'layers': ['ubuntu-noble']},
                      net='none', userns=userns, user='porto-alice' if userns else 'root',
                      group='porto-alice' if userns else 'root',
                      devices='/dev/null rw /dev/device-test/null 0600 root root') as ct:
        path = '/proc/{}/root/dev/device-test/null'.format(ct['root_pid'])
        # This request comes from the host: explicit root stays host root.
        ExpectEq(node_stat(path), (0o600, 0, 0, os.makedev(1, 3)))
        ct['devices'] = '/dev/null rw /dev/device-test/null 0640 65534 65534'
        ExpectEq(node_stat(path), (0o640, 65534, 65534, os.makedev(1, 3)))
        os.unlink(path)
        os.mknod(path, stat.S_IFCHR | 0o600, os.makedev(1, 5))
        ExpectException(ct.SetProperty, porto.exceptions.Busy, 'devices',
                        '/dev/null rw /dev/device-test/null 0600 root root')
        ExpectEq(os.stat(path).st_rdev, os.makedev(1, 5))


def test_descendant_nodes():
    with RunContainer(conn, 'device-pod', userns=True, net='none',
                      user='porto-alice', group='porto-alice'):
        with RunContainer(conn, 'device-pod/bob', root_volume={'layers': ['ubuntu-noble']},
                          user='porto-bob', group='porto-bob', command='sleep 60',
                          devices='/dev/null rw /dev/device-test/null 0600 root root') as ct:
            root = '/proc/{}/root'.format(ct['root_pid'])
            st = os.stat('/proc/{}'.format(ct['root_pid']))
            ExpectEq((st.st_uid, st.st_gid), (bob_uid, bob_gid))
            for path in ['/dev', '/dev/device-test']:
                st = os.stat(root + path)
                ExpectEq((st.st_uid, st.st_gid), (alice_uid, alice_gid))
            for path in ['/dev/null', '/dev/device-test/null']:
                st = os.stat(root + path)
                ExpectEq((st.st_uid, st.st_gid), (0, 0))
            ct['devices'] = ('/dev/null rw /dev/device-test/null 0640 root root; '
                             '/dev/zero rw /dev/device-test/new/zero 0600 porto-bob porto-bob')
            ExpectEq(node_stat(root + '/dev/device-test/null'), (0o640, 0, 0, os.makedev(1, 3)))
            ExpectEq(node_stat(root + '/dev/device-test/new/zero'), (0o600, bob_uid, bob_gid, os.makedev(1, 5)))
            st = os.stat(root + '/dev/device-test/new')
            ExpectEq((st.st_uid, st.st_gid), (alice_uid, alice_gid))


def test_extra_device_owners():
    config_name = 'test-device-extra-owners'
    config_path = '/etc/portod.conf.d/{}.conf'.format(config_name)
    previous_config = ''
    if os.path.exists(config_path):
        with open(config_path) as config_file:
            previous_config = config_file.read()
    try:
        # Reload resolves explicit owners while initializing the root container.
        ConfigurePortod(config_name, """
        container {
            extra_devices: "/dev/null rw /dev/device-extra/null 0640 porto-alice porto-bob"
        }
        """)
        with RunContainer(conn, 'device-extra-owners', root_volume={'layers': ['ubuntu-noble']},
                          net='none') as ct:
            path = '/proc/{}/root/dev/device-extra/null'.format(ct['root_pid'])
            ExpectEq(node_stat(path), (0o640, alice_uid, bob_gid, os.makedev(1, 3)))
    finally:
        ConfigurePortod(config_name, previous_config)


if __name__ == '__main__':
    test_paths()
    test_nodes(False)
    test_nodes(True)
    test_descendant_nodes()
    test_extra_device_owners()
