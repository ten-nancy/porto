import porto
from porto import rpc_pb2
from test_common import CreateContainer, ExpectEq, ExpectException


def test_property(conn, name):
    with CreateContainer(conn, 'test-unsupported-property') as ct:
        ExpectEq(ct[name], False)
        ct[name] = False
        for mode in ('app', 'os', 'host', 'job'):
            ct['virt_mode'] = mode
            ExpectException(ct.SetProperty, porto.exceptions.NotSupported, name, True)
            ExpectEq(ct[name], False)


def test_spec(conn, name):
    with CreateContainer(conn, 'test-unsupported-spec') as ct:
        ExpectException(ct.LoadSpec, porto.exceptions.NotSupported,
                        rpc_pb2.TContainerSpec(**{name: True}))
        ct.LoadSpec(rpc_pb2.TContainerSpec(**{name: False}))
        ExpectEq(getattr(ct.Dump().spec, name), False)
        ExpectEq(ct[name], False)


if __name__ == '__main__':
    conn = porto.Connection(timeout=30)
    test_property(conn, 'unshare_on_exec')
    test_spec(conn, 'unshare_on_exec')
