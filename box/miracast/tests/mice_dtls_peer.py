# SPDX-License-Identifier: GPL-3.0-only
"""Independent DTLS client for the MS-MICE socket fixture."""

import ctypes as c
import socket
import struct


class DtlsPeer:
    def __init__(self, library):
        api = c.CDLL(library)
        ptr, integer, long, size = c.c_void_p, c.c_int, c.c_long, c.c_size_t
        functions = [
            ("DTLS_client_method", ptr, []),
            ("SSL_CTX_new", ptr, [ptr]),
            ("SSL_CTX_free", None, [ptr]),
            ("SSL_CTX_ctrl", long, [ptr, integer, long, ptr]),
            ("SSL_CTX_set_options", c.c_uint64, [ptr, c.c_uint64]),
            ("SSL_new", ptr, [ptr]),
            ("SSL_free", None, [ptr]),
            ("SSL_set_bio", None, [ptr, ptr, ptr]),
            ("BIO_free", integer, [ptr]),
            ("SSL_set_connect_state", None, [ptr]),
            ("SSL_ctrl", long, [ptr, integer, long, ptr]),
            ("SSL_do_handshake", integer, [ptr]),
            ("SSL_get_error", integer, [ptr, integer]),
            ("SSL_write_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
            ("SSL_read_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
        ]
        self._use_dgram_mem = hasattr(api, "BIO_s_dgram_mem")
        if self._use_dgram_mem:
            functions.extend([
                ("BIO_s_dgram_mem", ptr, []),
                ("BIO_new", ptr, [ptr]),
                ("BIO_ctrl_pending", size, [ptr]),
                ("BIO_write_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
                ("BIO_read_ex", integer, [ptr, ptr, size, c.POINTER(size)]),
            ])
        else:
            functions.extend([
                ("BIO_new_dgram", ptr, [integer, integer]),
                ("BIO_ctrl", long, [ptr, integer, long, ptr]),
            ])
        for name, result, args in functions:
            func = getattr(api, name)
            func.restype = result
            func.argtypes = args
        self.api = api
        self.ctx = None
        self.ssl = None
        self.rx = None
        self.tx = None
        self._ssl_sock = None
        self._peer_sock = None
        unowned_bios = []
        try:
            self.ctx = api.SSL_CTX_new(api.DTLS_client_method())
            assert self.ctx
            # SSL_CTRL_SET_MIN_PROTO_VERSION, DTLS1_2_VERSION and SSL_OP_NO_QUERY_MTU.
            assert api.SSL_CTX_ctrl(self.ctx, 123, 0xfefd, None) == 1
            api.SSL_CTX_set_options(self.ctx, 1 << 12)
            self.ssl = api.SSL_new(self.ctx)
            assert self.ssl
            if self._use_dgram_mem:
                rx = api.BIO_new(api.BIO_s_dgram_mem())
                if rx:
                    unowned_bios.append(rx)
                tx = api.BIO_new(api.BIO_s_dgram_mem())
                if tx:
                    unowned_bios.append(tx)
                assert rx and tx
                api.SSL_set_bio(self.ssl, rx, tx)
                unowned_bios.clear()
                self.rx = rx
                self.tx = tx
            else:
                self._ssl_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                self._peer_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                self._ssl_sock.bind(("127.0.0.1", 0))
                self._peer_sock.bind(("127.0.0.1", 0))
                peer_ip, peer_port = self._peer_sock.getsockname()
                self._ssl_sock.connect((peer_ip, peer_port))
                self._peer_sock.connect(self._ssl_sock.getsockname())
                self._ssl_sock.setblocking(False)
                self._peer_sock.setblocking(False)
                bio = api.BIO_new_dgram(self._ssl_sock.fileno(), 0)  # BIO_NOCLOSE
                assert bio
                unowned_bios.append(bio)
                sockaddr = struct.pack(
                    "=HH4s8s", socket.AF_INET, socket.htons(peer_port),
                    socket.inet_aton(peer_ip), b"\x00" * 8,
                )
                # BIO_CTRL_DGRAM_SET_CONNECTED = 32
                assert api.BIO_ctrl(bio, 32, 0, c.c_char_p(sockaddr)) == 1
                api.SSL_set_bio(self.ssl, bio, bio)
                unowned_bios.clear()
                self.rx = bio
                self.tx = bio
            api.SSL_set_connect_state(self.ssl)
            assert api.SSL_ctrl(self.ssl, 17, 1800, None) > 0  # SSL_CTRL_SET_MTU
        except BaseException:
            for bio in unowned_bios:
                self.api.BIO_free(bio)
            self.close()
            raise

    def close(self):
        if self.ssl is not None:
            self.api.SSL_free(self.ssl)
            self.ssl = None
            self.rx = None
            self.tx = None
        if self.ctx is not None:
            self.api.SSL_CTX_free(self.ctx)
            self.ctx = None
        if self._ssl_sock is not None:
            self._ssl_sock.close()
            self._ssl_sock = None
        if self._peer_sock is not None:
            self._peer_sock.close()
            self._peer_sock = None

    def feed(self, data):
        if self._use_dgram_mem:
            n = c.c_size_t()
            assert self.api.BIO_write_ex(self.rx, data, len(data), c.byref(n)) == 1
            assert n.value == len(data)
        else:
            assert self._peer_sock.send(data) == len(data)

    def packets(self):
        max_datagram = 4096
        if self._use_dgram_mem:
            while True:
                pending = self.api.BIO_ctrl_pending(self.tx)
                if not pending:
                    break
                assert pending <= max_datagram, f"DTLS datagram exceeded {max_datagram} bytes ({pending})"
                buf = c.create_string_buffer(max_datagram)
                n = c.c_size_t()
                assert self.api.BIO_read_ex(self.tx, buf, len(buf), c.byref(n)) == 1
                yield buf.raw[:n.value]
        else:
            msg_trunc = getattr(socket, "MSG_TRUNC", 0)
            while True:
                try:
                    data, _ancdata, flags, _addr = self._peer_sock.recvmsg(max_datagram + 1)
                except BlockingIOError:
                    break
                if (flags & msg_trunc) or len(data) > max_datagram:
                    raise AssertionError(
                        f"DTLS UDP datagram truncated or exceeded {max_datagram} bytes "
                        f"(len={len(data)}, flags={flags:#x})"
                    )
                yield data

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
