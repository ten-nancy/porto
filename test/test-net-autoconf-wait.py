import os

import porto
from test_common import ConfigurePortod, CreateContainer, ExpectEq, ExpectIn, RunContainer


def CheckAutoconf(conn, name, userns):
    with CreateContainer(conn, name) as ct:
        for key, value in dict(command='true', userns=userns,
                               user='porto-alice', group='porto-alice',
                               net='L3 veth; autoconf veth',
                               sysctl='net.ipv6.conf.veth.disable_ipv6: 1').items():
            ct.SetProperty(key, value)

        # With IPv6 disabled, autoconf must fail before the command executes.
        try:
            ct.Start()
        except porto.exceptions.Unknown as error:
            ExpectIn('Network autoconf timeout', str(error))
        else:
            raise AssertionError('Started without waiting for an IPv6 address')
        ExpectEq(ct['state'], 'stopped')

        ct.SetProperty('net', 'L3 veth')
        ct.Start()
        ct.WaitContainer(timeout=10)
        ExpectEq(ct['exit_code'], '0')


def main():
    conn = porto.Connection(timeout=30)
    config_name = 'test-net-autoconf-wait'
    config_path = '/etc/portod.conf.d/{}.conf'.format(config_name)
    previous_config = ''
    if os.path.exists(config_path):
        with open(config_path) as config_file:
            previous_config = config_file.read()
    try:
        ConfigurePortod(config_name, 'network { autoconf_timeout_s: 2 }')
        CheckAutoconf(conn, 'autoconf-wait', False)
        CheckAutoconf(conn, 'autoconf-wait', True)
        with RunContainer(conn, 'autoconf-wait-parent', userns=True, net='none',
                          user='porto-alice', group='porto-alice'):
            CheckAutoconf(conn, 'autoconf-wait-parent/child', False)
    finally:
        ConfigurePortod(config_name, previous_config)


if __name__ == '__main__':
    main()
