"""Private review copy only. Never edit the original, transmit files or log field values."""
import os
import re
import sys
from pathlib import Path

WIRE = re.compile(r'(IN|OUT) ([A-Za-z][A-Za-z0-9_]* \(blockLength=\d+, templateId=\d+, schemaId=\d+, version=\d+(?:, \w+=[^\r\n]*)?\))')


def extract(lines):
    messages = []
    for n, line in enumerate(lines, 1):
        line = line.rstrip('\r\n')
        m = WIRE.fullmatch(line)
        if not m:
            if re.match(r'^\s*(?:IN|OUT)\b', line) or 'blockLength=' in line:
                raise ValueError(f'malformed message at line {n}')
            continue
        msg = m[2]
        clean = msg.replace('Credentials="[REDACTED]"', '')
        if re.search(r'credentials|password|token=|<unsupported>', clean, re.I):
            raise ValueError(f'unredacted or unsupported field at line {n}')
        messages.append(msg)
    if not messages or not messages[0].startswith('Establish ('):
        raise ValueError('missing session start')
    return messages


def export(source, target):
    messages = extract(Path(source).read_text(encoding='utf-8').splitlines())
    with os.fdopen(os.open(target, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), 'w', encoding='utf-8') as out:
        out.writelines(msg + '\n' for msg in messages)
    return len(messages)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit('usage: cert_export.py SOURCE.cert.log NEW_PRIVATE_FILE')
    print(export(*sys.argv[1:]), 'messages for private review')
