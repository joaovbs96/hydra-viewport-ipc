"""A producer for dmabuf.test.js that sends any messages to the socket for descriptors, because Node cannot send descriptors.

  python3 send_handles.py <socket> <list>

The list is JSON: [kind, gen, number, descriptors] for each message, or a text for bytes that are no message. The descriptors are
files with the bytes 'picture', or with a number below zero pipes that stay silent. Then it prints "sent" and waits for the end
of its input.
"""
import json
import os
import socket
import struct
import sys
import tempfile

connection = socket.socket(socket.AF_UNIX)
connection.connect(sys.argv[1])
for message in json.loads(sys.argv[2]):
    if isinstance(message, str):
        connection.sendall(message.encode())
        continue
    kind, gen, number, count = message
    ends = []
    if count < 0:
        ends = [os.pipe() for _ in range(-count)]
        fds = [read for read, _ in ends]
    else:
        fds = [tempfile.TemporaryFile() for _ in range(count)]
        for f in fds:
            f.write(b"picture")
            f.flush()
        ends, fds = fds, [f.fileno() for f in fds]
    head = struct.pack("<IIQ", kind, gen, number)
    if fds:
        socket.send_fds(connection, [head], fds)
    else:
        connection.sendall(head)
print("sent", flush=True)
sys.stdin.read()
