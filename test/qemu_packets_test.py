"""Tests of ci/qemu-packets.py with recordings made here.

Usage: python test/qemu_packets_test.py
"""
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
AIRFROG = (bytes.fromhex('525400123456'), bytes([10, 0, 2, 15]))
QEMU = (bytes.fromhex('52550a000202'), bytes([10, 0, 2, 2]))
SYN, ACK = 2, 16
# 2026-01-01 12:00:00 UTC.
END = 1767268800

failures = 0


def check(ok, what, output=''):
    global failures
    if not ok:
        failures += 1
        print(output)
    print('%s %s' % ('ok  ' if ok else 'FAIL', what))


def tcp(time, to_airfrog, port, flags, seq, ack=0, data=b''):
    source, destination = (QEMU, AIRFROG) if to_airfrog else (AIRFROG, QEMU)
    ports = (port, 80) if to_airfrog else (80, port)
    segment = struct.pack('!HHIIBBHHH', *ports, seq, ack, 5 << 4, flags, 1024, 0, 0) + data
    ip = struct.pack('!BBHHHBBH', 0x45, 0, 20 + len(segment), 0, 0, 64, 6, 0) + source[1] + destination[1]
    return time, destination[0] + source[0] + b'\x08\x00' + ip + segment


def recording(packets):
    out = struct.pack('<IHHiIII', 0xa1b2c3d4, 2, 4, 0, 0, 65536, 1)
    for time, frame in packets:
        out += struct.pack('<IIII', int(time), round(time % 1 * 1e6), len(frame), len(frame)) + frame
    return out


def card(events):
    """The card's log, with (time, length, outcome) for each packet received.
    Its clock is 100 s ahead of the recording's."""
    out = 'Adding SPI flash device\n'
    for time, length, outcome in events:
        stamp = '7@%.6f:open_eth_receive' % (time + 100)
        out += '%s RX: len: %d\n' % (stamp, length)
        if outcome == 'stored':
            out += '%s_desc RX: 0x3fcc8f3c, len_flags: 0x00404000\n' % stamp
        elif outcome == 'rejected':
            out += '%s_reject RX: rejected\n' % stamp
    return out


def display(directory, data, log=None):
    """ci/qemu-packets.py's output for a recording last written at END."""
    path = os.path.join(directory, 'uart-ws.pcap')
    with open(path, 'wb') as f:
        f.write(data)
    os.utime(path, (END, END))
    command = [sys.executable, '-I', os.path.join(ROOT, 'ci', 'qemu-packets.py'), path]
    if log is not None:
        command.append(os.path.join(directory, 'uart-ws-card.log'))
        with open(command[-1], 'w') as f:
            f.write(log)
    result = subprocess.run(command, capture_output=True, text=True)
    return result.stdout if result.returncode == 0 else result.stderr


def answered(start, port):
    return [tcp(start, True, port, SYN, 1000),
            tcp(start + 0.001, False, port, SYN | ACK, 5000, 1001),
            tcp(start + 0.002, True, port, ACK, 1001, 5001, b'GET /')]


with tempfile.TemporaryDirectory() as directory:
    out = display(directory, recording(answered(1, 40000)))
    check('11:59:59.998 to   Airfrog  TCP 40000>80    SYN         seq 0 len 0\n' in out and
          'from Airfrog  TCP    80>40000 SYN ACK     seq 0 ack 1 len 0\n' in out and
          'ACK         seq 1 ack 1 len 5\n' in out and 'never' not in out and 'again' not in out,
          'an answered connection', out)

    lost = [tcp(1, True, 40001, SYN, 1000), tcp(7, True, 40001, SYN, 1000)]
    out = display(directory, recording(lost))
    check('seq 0 len 0  <- SYN never answered\n' in out and
          '<- SYN sent again, SYN never answered\n' in out, 'a SYN sent twice and never answered', out)

    late = lost + [tcp(7.001, False, 40001, SYN | ACK, 5000, 1001)]
    out = display(directory, recording(late))
    check('<- SYN sent again\n' in out and 'never' not in out, 'a connection answered after the second SYN', out)

    out = display(directory, recording(answered(1, 40000))[:-3])
    check('ends part way through a packet' in out and 'SYN ACK' in out and 'len 5' not in out,
          'a recording cut off in a packet', out)

    out = display(directory, b'')
    check(out.endswith('has no packets.\n'), 'an empty recording', out)

    # One unanswered connection, then more answered ones than fit, one of them
    # long.
    many = lost + [p for i in range(100) for p in answered(8 + i * 0.01, 41000 + i)]
    many += [tcp(9 + i * 0.001, True, 42000, SYN if i == 0 else ACK, 1000 + i) for i in range(500)]
    out = display(directory, recording(many))
    check(len(out.splitlines()) <= 200 and 'SYN never answered' in out and
          'of them left out' in out and 'packets of this connection left out' in out,
          'more packets than are displayed', out)

    # Packets to Airfrog with 1 to 7 bytes of data past the 60 byte padding, so
    # each has its own length.
    sent = [tcp(i, True, 40000, ACK, 1000, data=bytes(6 + i)) for i in range(1, 8)]
    lengths = [len(frame) for _, frame in sent]
    outcomes = {1: 'stored', 2: 'stored', 3: 'stored', 5: 'rejected', 6: 'lost'}
    events = [(i, lengths[i - 1], outcome) for i, outcome in outcomes.items()]
    events.append((8.5, lengths[6], 'stored'))
    out = display(directory, recording(sent), card(events))
    notes = [line.partition('  <- ')[2] for line in out.splitlines() if ' to   Airfrog' in line]
    check(notes == ['', '', '', 'card never received it', 'card rejected it', "card didn't store it",
                    'card stored it 1.5 s late'] and 'Sent to Airfrog: 7. Stored by the card: 4.\n' in out,
          "the card's log", out)

    # Two packets of one length sent together, and one of them received.
    same = sent[:3] + [tcp(4, True, 40000, ACK, 1000), tcp(4.001, True, 40000, ACK, 1001)]
    events = [(i, lengths[i - 1], 'stored') for i in (1, 2, 3)] + [(4.001, 60, 'stored')]
    out = display(directory, recording(same), card(events))
    check(out.count("can't tell if the card stored it") == 2 and 'never received' not in out,
          'a packet that either of two could be', out)

    # The same two sent apart.
    apart = same[:4] + [tcp(5, True, 40000, ACK, 1001)]
    events[-1] = (5, 60, 'stored')
    out = display(directory, recording(apart), card(events))
    check('ack 0 len 0  <- card never received it' in out and out.count('<-') == 1,
          'a packet told from another of its length by its time', out)

    # Two packets that waited for the card, logged together just after the
    # second was sent.
    waited = same[:3] + [tcp(5, True, 40000, ACK, 1000), tcp(6.999, True, 40000, ACK, 1001)]
    events = [(i, lengths[i - 1], 'stored') for i in (1, 2, 3)] + [(7, 60, 'stored')] * 2
    out = display(directory, recording(waited), card(events))
    check('ack 0 len 0  <- card stored it 2.0 s late' in out and out.count('<-') == 1,
          'packets that waited for the card', out)

    out = display(directory, recording(sent), card([(1, 999, 'stored')]))
    check("doesn't fit the recording" in out and out.count('card never received it') == 7,
          'a length the recording lacks', out)

    # One event too many at one length.
    events = [(1, lengths[0], 'stored'), (1.001, lengths[0], 'stored')]
    events += [(i, lengths[i - 1], 'stored') for i in range(2, 8)]
    out = display(directory, recording(sent), card(events))
    check("doesn't fit the recording" in out and out.count('<-') == 1 and
          "len 7  <- can't tell" in out, 'an event too many', out)

    # A frame from QEMU's IPv6 address is one to Airfrog.
    time, frame = sent[0]
    out = display(directory, recording([(time, frame[:6] + bytes.fromhex('525600000002') + frame[12:])]),
                  card([(1, lengths[0], 'stored')]))
    check('to   Airfrog' in out and '<-' not in out and 'Sent to Airfrog: 1.' in out,
          "a frame from QEMU's IPv6 address", out)

    out = display(directory, recording(sent), 'Adding SPI flash device\n')
    check(out.count('card never received it') == 7, 'a log without events', out)

    out = display(directory, recording(sent))
    check('card' not in out and 'ACK' in out, 'no log given', out)

sys.exit(1 if failures else 0)
