"""Decode the Codex SSE body using the same optional shared library as the client."""
import ctypes


def decode_request(headers, raw, libraries):
    if not libraries:
        assert not headers.get('Content-Encoding')
        return raw
    assert headers.get_all('Content-Encoding') == ['zstd']
    lib = ctypes.CDLL(libraries[0])
    lib.ZSTD_decompress.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
    lib.ZSTD_decompress.restype = ctypes.c_size_t
    plain = ctypes.create_string_buffer(1024 * 1024)
    size = lib.ZSTD_decompress(plain, len(plain), raw, len(raw))
    assert 0 < size <= len(plain)
    return plain.raw[:size]
