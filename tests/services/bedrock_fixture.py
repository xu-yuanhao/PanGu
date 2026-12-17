"""Generate AWS event stream frames for the local service consumers."""
import json
import struct
import zlib


def frame(name, value, kind='event'):
    headers = b''
    fields = [(':message-type', kind), (':content-type','application/json')]
    if kind == 'error':
        fields.extend([(':error-code',name),(':error-message',value['message'])])
    else:
        fields.append((':'+kind+'-type',name))
    for key, text in fields:
        headers += bytes([len(key)]) + key.encode() + struct.pack('>BH',7,len(text)) + text.encode()
    payload = json.dumps(value).encode()
    prelude = struct.pack('>II',16+len(headers)+len(payload),len(headers))
    data = prelude + struct.pack('>I',zlib.crc32(prelude)) + headers + payload
    return data + struct.pack('>I',zlib.crc32(data))
