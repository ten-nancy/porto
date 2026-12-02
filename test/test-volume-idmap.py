#!/usr/bin/python3

import errno
import os
from pathlib import Path
import stat

import porto
from test_common import (AsAlice, AsRoot, CreateVolume, ExpectEq, ExpectException,
                         RunContainer, alice_uid, alice_gid, bob_uid, bob_gid)


conn = porto.Connection(timeout=30)
files = {
    'root': (0, 0, 0o4755),
    'root-user': (0, bob_gid, 0o640),
    'root-group': (bob_uid, 0, 0o640),
    'non-root': (bob_uid, bob_gid, 0o640),
}


def make_layer(path):
    (path / 'nested').mkdir(parents=True)
    for name, (uid, gid, mode) in files.items():
        (path / 'nested' / name).write_text(name + '\n')
        os.chown(path / 'nested' / name, uid, gid)
        os.chmod(path / 'nested' / name, mode)
    (path.parent / 'outside').write_text('outside\n')
    (path / 'link').symlink_to(path.parent / 'outside')


def check_layer(path, owner):
    for name, (uid, gid, mode) in files.items():
        st = (path / 'nested' / name).stat()
        ExpectEq((st.st_uid, st.st_gid), (uid or owner[0], gid or owner[1]))
        ExpectEq(stat.S_IMODE(st.st_mode), mode)
        ExpectEq((path / 'nested' / name).read_text(), name + '\n')
    for name in ['nested', 'link']:
        st = (path / name).lstat()
        ExpectEq((name, st.st_uid, st.st_gid), (name, *owner))


def check_readonly(path):
    for target in [path / 'nested' / 'root', path / 'new-file']:
        try:
            target.write_text('must fail')
        except OSError as error:
            ExpectEq(error.errno, errno.EROFS)
        else:
            raise AssertionError('Write succeeded on read-only volume: {}'.format(target))


def test_idmap(layer, userns, read_only=False):
    with RunContainer(conn, 'volume-idmap', userns=userns, net='none',
                      user='porto-alice', group='porto-alice') as ct:
        with CreateVolume(conn, backend='overlay', layers=[str(layer)], idmap=ct.name,
                          read_only=str(read_only).lower()) as volume:
            ExpectEq(volume.GetProperty('idmap'), ct.name)
            # Writable volume roots receive volume credentials after backend setup.
            owner = (alice_uid, alice_gid) if userns and read_only else (0, 0)
            ExpectEq((os.stat(volume.path).st_uid, os.stat(volume.path).st_gid), owner)
            check_layer(Path(volume.path), (alice_uid, alice_gid) if userns else (0, 0))
            ExpectEq(os.readlink(Path(volume.path) / 'link'), str(layer.parent / 'outside'))
            check_layer(layer, (0, 0))
            ExpectEq((layer.parent / 'outside').stat().st_uid, 0)
            ExpectEq((layer.parent / 'outside').stat().st_gid, 0)
            ExpectEq((layer.parent / 'outside').read_text(), 'outside\n')
            if read_only:
                check_readonly(Path(volume.path))
        ExpectException(conn.CreateVolume, porto.exceptions.InvalidValue, backend='native', idmap=ct.name)


def test_descendant_idmap(layer):
    with RunContainer(conn, 'idmap-pod', userns=True, net='none', user='porto-alice', group='porto-alice'):
        with RunContainer(conn, 'idmap-pod/bob', user='porto-bob', group='porto-bob') as ct:
            for read_only in ['false', 'true']:
                with CreateVolume(conn, backend='overlay', layers=[str(layer)], idmap=ct.name,
                                  read_only=read_only) as volume:
                    ExpectEq(volume.GetProperty('idmap'), ct.name)
                    check_layer(Path(volume.path), (alice_uid, alice_gid))
                    check_layer(layer, (0, 0))
                    if read_only == 'true':
                        check_readonly(Path(volume.path))


def test_structured_idmap(layer):
    with RunContainer(conn, 'idmap-spec', userns=True, net='none',
                      user='porto-alice', group='porto-alice') as ct:
        for read_only in [False, True]:
            volume = conn.NewVolume({
                'backend': 'overlay',
                'layers': [str(layer)],
                'idmap': ct.name,
                'read_only': read_only,
            })
            try:
                ExpectEq(volume['idmap'], ct.name)
                ExpectEq(conn.GetVolume(volume['path'])['idmap'], ct.name)
                check_layer(Path(volume['path']), (alice_uid, alice_gid))
                check_layer(layer, (0, 0))
                if read_only:
                    check_readonly(Path(volume['path']))
            finally:
                conn.DestroyVolume(volume['path'])
        ExpectException(conn.NewVolume, porto.exceptions.InvalidValue,
                        {'backend': 'native', 'idmap': ct.name})


def test_idmap_permission(layer):
    with RunContainer(conn, 'idmap-root-owned', userns=True, net='none',
                      user='porto-alice', group='porto-alice') as root_ct:
        with RunContainer(conn, 'idmap-alice-owned', userns=True, net='none',
                          user='porto-alice', group='porto-alice', owner_user='porto-alice') as alice_ct:
            try:
                AsAlice()
                client = porto.Connection(timeout=30)
                ExpectException(client.CreateVolume, porto.exceptions.Permission,
                                backend='overlay', layers=[str(layer)], idmap=root_ct.name)
                with CreateVolume(client, backend='overlay', layers=[str(layer)], idmap=alice_ct.name) as volume:
                    ExpectEq(volume.GetProperty('idmap'), alice_ct.name)
                    mapped = (Path(volume.path) / 'nested' / 'root').stat()
                    ExpectEq((mapped.st_uid, mapped.st_gid), (alice_uid, alice_gid))
            finally:
                AsRoot()


def test_idmap_shares(layer):
    with RunContainer(conn, 'idmap-shares', userns=True, net='none',
                      user='porto-alice', group='porto-alice') as ct:
        spec = {
            'backend': 'overlay',
            'layers': [str(layer)],
            'idmap': ct.name,
            'shares': [{'path': 'shared', 'origin_path': str(layer)}],
        }
        ExpectException(conn.NewVolume, porto.exceptions.InvalidValue, spec)
        check_layer(layer, (0, 0))
        spec['shares'][0]['cow'] = True
        for read_only in [False, True]:
            spec['read_only'] = read_only
            volume = conn.NewVolume(spec)
            try:
                check_layer(Path(volume['path']) / 'shared', (alice_uid, alice_gid))
                check_layer(layer, (0, 0))
                if read_only:
                    check_readonly(Path(volume['path']) / 'shared')
            finally:
                conn.DestroyVolume(volume['path'])
        check_layer(layer, (0, 0))


if __name__ == '__main__':
    with CreateVolume(conn, backend='native') as source:
        layer = Path(source.path) / 'layer'
        make_layer(layer)
        for userns in [True, False]:
            for read_only in [False, True]:
                test_idmap(layer, userns, read_only)
        test_descendant_idmap(layer)
        test_structured_idmap(layer)
        test_idmap_permission(layer)
        test_idmap_shares(layer)
