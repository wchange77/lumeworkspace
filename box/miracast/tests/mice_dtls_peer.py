# SPDX-License-Identifier: GPL-3.0-only
"""Independent DTLS client for the MS-MICE socket fixture."""

import ctypes as c


class DtlsPeer:
    def __init__(self, library):
        api = c.CDLL(library)
        ptr, integer, long, size = c.c_void_p, c.c_int, c.c_long, c.c_size_t
        functions = (
            ("DTLS_client_method", ptr, []),
            ("SSL_CTX_new", ptr, [ptr]),
            ("SSL_CTX_free", None, [ptr]),
            ("SSL_CTX_ctrl", long, [ptr, integer, long, ptr]),
            ("SSL_CTX_set_options", c.c_uint64, [ptr, c.c_uint64]),
            ("SSL_new", ptr, [ptr]),
            ("SSL_free", None, [ptr]),
            ("SSL_set_bio", None, [ptr, ptr, ptr]),
            ("SSL_set_connect_state", None, [ptr]),
            ("SSL_ctrl", long, [ptr, integer, long, ptr]),
            ("SSL_do_handshake", integer, [ptr]),
            ("SSL_get_error", integer, [ptr, integer]),
            ("SSL_write_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
            ("SSL_read_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
            ("BIO_s_dgram_mem", ptr, []),
            ("BIO_new", ptr, [ptr]),
            ("BIO_ctrl_pending", size, [ptr]),
            ("BIO_write_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
            ("BIO_read_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
        )
        for name, result, args in functions:
            func = getattr(api, name)
            func.restype = result
            func.argtypes = args
        self.api = api
        self.ctx = api.SSL_CTX_new(api.DTLS_client_method())
        assert self.ctx
        # SSL_CTRL_SET_MIN_PROTO_VERSION, DTLS1_2_VERSION and SSL_OP_NO_QUERY_MTU.
        assert api.SSL_CTX_ctrl(self.ctx, 123, 0xfefd, None) == 1
        api.SSL_CTX_set_options(self.ctx, 1 << 12)
        self.ssl = api.SSL_new(self.ctx)
        self.rx = api.BIO_new(api.BIO_s_dgram_mem())
        self.tx = api.BIO_new(api.BIO_s_dgram_mem())
        assert self.ssl and self.rx and self.tx
        api.SSL_set_bio(self.ssl, self.rx, self.tx)
        api.SSL_set_connect_state(self.ssl)
        assert api.SSL_ctrl(self.ssl, 17, 1800, None) > 0  # SSL_CTRL_SET_MTU

    def close(self):
        self.api.SSL_free(self.ssl)
        self.api.SSL_CTX_free(self.ctx)

    def feed(self, data):
        n = c.c_size_t()
        assert self.api.BIO_write_ex(self.rx, data, len(data), c.byref(n)) == 1
        assert n.value == len(data)

    def packets(self):
        while self.api.BIO_ctrl_pending(self.tx):
            buf = c.create_string_buffer(4096)
            n = c.c_size_t()
            assert self.api.BIO_read_ex(self.tx, buf, len(buf), c.byref(n)) == 1
            yield buf.raw[:n.value]

    def handshake(self, send, receive):
        for _ in range(12):
            rc = self.api.SSL_do_handshake(self.ssl)
            if rc != 1:
                assert self.api.SSL_get_error(self.ssl, rc) == 2  # SSL_ERROR_WANT_READ
            for packet in self.packets():
                send(packet)
            if rc == 1:
                return
            self.feed(receive())
        raise AssertionError("DTLS did not complete")

    def seal(self, payload):
        n = c.c_size_t()
        assert self.api.SSL_write_ex(self.ssl, payload, len(payload), c.byref(n)) == 1
        assert n.value == len(payload)
        (packet,) = self.packets()
        return packet

    def open(self, payload):
        self.feed(payload)
        buf = c.create_string_buffer(4096)
        n = c.c_size_t()
        assert self.api.SSL_read_ex(self.ssl, buf, len(buf), c.byref(n)) == 1
        return buf.raw[:n.value]
