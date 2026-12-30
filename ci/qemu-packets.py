"""Displays the last packets of a recording of QEMU's network, which
ci/qemu.sh makes with QEMU's filter-dump: every packet of each TCP connection
opened in the last 20 s, then the last 40 packets not already displayed, in
about 200 lines at most.

Usage: python ci/qemu-packets.py recording.pcap [card.log]

A packet "to Airfrog" is one QEMU's network sent to the emulated network card,
whether or not the firmware read it. Sequence and acknowledgement numbers
count from each side's SYN.

card.log contains the card's receive events. With it, each packet to Airfrog
that the card didn't store, or stored late, is marked. The log doesn't identify
packets, so they are matched by length, order and time.
"""
import bisect
import collections
import datetime
import os
import re
import socket
import struct
import sys

WINDOW = 20
LAST = 40
# The lines left for connections after the headings and the last packets.
CONNECTION_LINES = 150
# A packet the card can receive at once is logged within this many seconds of
# being recorded.
DIRECT = 0.02
# A packet stored this many seconds after it was sent is marked.
LATE = 1
EVENT = re.compile(r'@(\d+\.\d+):open_eth_(receive\w*)(?: RX: len: (\d+))?')
FIN, SYN, RST, PSH, ACK, URG = 1, 2, 4, 8, 16, 32
FLAGS = ((SYN, 'SYN'), (FIN, 'FIN'), (RST, 'RST'), (PSH, 'PSH'), (ACK, 'ACK'), (URG, 'URG'))


class Packet:
    def __init__(self, time, frame):
        self.time = time
        # QEMU's own MAC addresses start 52:55, and 52:56 for IPv6.
        self.from_airfrog = frame[6:8] not in (b'\x52\x55', b'\x52\x56')
        self.connection = None
        self.note = ''
        # The card pads a shorter frame.
        self.length = max(len(frame), 60)
        self.text = describe(self, frame)


def describe(packet, frame):
    if len(frame) < 14:
        return '%d byte frame' % len(frame)
    kind = struct.unpack_from('!H', frame, 12)[0]
    data = frame[14:]
    if kind == 0x0806 and len(data) >= 28:
        op = struct.unpack_from('!H', data, 6)[0]
        sender, target = socket.inet_ntoa(data[14:18]), socket.inet_ntoa(data[24:28])
        if op == 1:
            return 'ARP who has %s, asks %s' % (target, sender)
        return 'ARP %s is at %s' % (sender, data[8:14].hex(':'))
    if kind != 0x0800 or len(data) < 20:
        return 'ethertype 0x%04x, %d bytes' % (kind, len(data))
    header = (data[0] & 15) * 4
    total = struct.unpack_from('!H', data, 2)[0]
    protocol = data[9]
    ip = data[header:total]
    if protocol == 1 and len(ip) >= 2:
        return 'ICMP type %d code %d' % (ip[0], ip[1])
    if protocol == 17 and len(ip) >= 8:
        source, destination = struct.unpack_from('!HH', ip)
        return 'UDP %d>%d len %d' % (source, destination, len(ip) - 8)
    if protocol != 6 or len(ip) < 20:
        return 'IP protocol %d, %d bytes' % (protocol, len(ip))
    source, destination, seq, ack, offset, flags = struct.unpack_from('!HHIIBB', ip)
    ends = [(data[12:16], source), (data[16:20], destination)]
    if not packet.from_airfrog:
        ends.reverse()
    packet.tcp = (tuple(ends), source, destination, seq, ack, flags, len(ip) - (offset >> 4) * 4)
    return 'TCP'


def read(path):
    """The recording's packets, and whether it ends part way through one."""
    with open(path, 'rb') as f:
        data = f.read()
    if not data:
        return [], False
    if len(data) < 24:
        return [], True
    order = {b'\xd4\xc3\xb2\xa1': '<', b'\xa1\xb2\xc3\xd4': '>'}.get(data[:4])
    if order is None:
        sys.exit('%s is not a pcap file' % path)
    packets = []
    at = 24
    while at + 16 <= len(data):
        seconds, micros, length = struct.unpack_from(order + 'III', data, at)
        if at + 16 + length > len(data):
            break
        packets.append(Packet(seconds + micros / 1e6, data[at + 16:at + 16 + length]))
        at += 16 + length
    return packets, at != len(data)


class Event:
    """A packet the card received, and what it did with it."""

    def __init__(self, time, length):
        self.time = time
        self.length = length
        self.rejected = False
        self.stored = False


def read_log(path):
    events = []
    with open(path, errors='replace') as f:
        for match in filter(None, map(EVENT.search, f)):
            time, name, length = match.groups()
            if name == 'receive' and length:
                events.append(Event(float(time), int(length)))
            elif events and name == 'receive_reject':
                events[-1].rejected = True
            elif events and name == 'receive_desc':
                events[-1].stored = True
    return events


def clock_difference(events, by_length):
    """The log's clock less the recording's, or None if it isn't clear. It is
    the difference that the most events share with a packet of their length."""
    sample = events[::max(1, len(events) // 100)]
    found = sorted((e.time - p.time, i) for i, e in enumerate(sample) for p in by_length.get(e.length, ()))
    # The number of events in each window of DIRECT seconds.
    windows = []
    inside = {}
    end = 0
    for start, (difference, i) in enumerate(found):
        while end < len(found) and found[end][0] <= difference + DIRECT:
            inside[found[end][1]] = inside.get(found[end][1], 0) + 1
            end += 1
        windows.append((len(inside), difference, found[(start + end - 1) // 2][0]))
        inside[i] -= 1
        if not inside[i]:
            del inside[i]
    if not windows:
        return None
    count, at, middle = max(windows)
    other = max((n for n, d, _ in windows if abs(d - at) > DIRECT), default=0)
    return middle if count >= 3 and count > other else None


def align(candidates):
    """The first and the last packet each event can be, the events being in the
    packets' order, or None if they can't be. candidates has a (start, end) of
    packets for each event."""
    first = []
    after = -1
    for start, end in candidates:
        after = max(start, after + 1)
        if after >= end:
            return None
        first.append(after)
    last = []
    before = float('inf')
    for start, end in reversed(candidates):
        before = min(end, before) - 1
        last.append(before)
    return list(zip(first, reversed(last)))


def match(sent, events, difference):
    """Notes each packet of one length that the card didn't store, or stored
    late. Returns False if the events don't fit the packets."""
    times = [p.time for p in sent]
    any_time, near = [], []
    for event in events:
        first = end = len(sent)
        if difference is not None:
            at = event.time - difference
            end = bisect.bisect_right(times, at + DIRECT)
            first = bisect.bisect_left(times, at - DIRECT)
        any_time.append((0, end))
        near.append((first, end))
    # An event is matched to a packet sent when it was logged, unless there are
    # more such events than packets: packets that waited for the card are
    # logged together, later.
    claims = collections.Counter(near)
    candidates = [(first, end) if claims[first, end] <= end - first else (0, end)
                  for first, end in near]
    found = align(candidates)
    if found is None:
        candidates = any_time
        found = align(candidates)
    matched, possible = {}, set()
    if found is None:
        possible.update(range(len(sent)))
    else:
        for event, (first, last) in zip(events, found):
            if first == last:
                matched[first] = event
            else:
                possible.update(range(first, last + 1))
    for i, packet in enumerate(sent):
        event = matched.get(i)
        if event is None:
            packet.note = "can't tell if the card stored it" if i in possible else 'card never received it'
        elif event.rejected:
            packet.note = 'card rejected it'
        elif not event.stored:
            packet.note = "card didn't store it"
        elif difference is not None and event.time - difference - packet.time > LATE:
            packet.note = 'card stored it %.1f s late' % (event.time - difference - packet.time)
    return found is not None


def mark(packets, events):
    """Notes the packets to Airfrog from the card's events. Returns False if
    the events of some length don't fit the packets."""
    sent, received = {}, {}
    for packet in packets:
        if not packet.from_airfrog:
            sent.setdefault(packet.length, []).append(packet)
    for event in events:
        received.setdefault(event.length, []).append(event)
    difference = clock_difference(events, sent)
    fits = [match(sent.get(n, []), received.get(n, []), difference) for n in sent.keys() | received.keys()]
    return all(fits)


def add_note(packet, note):
    packet.note += (', ' if packet.note else '') + note


def connections(packets):
    """Fills in each TCP packet's text and note, and returns the connections,
    each a list of packets."""
    found = []
    current = {}
    for packet in packets:
        if packet.text != 'TCP':
            continue
        ends, source, destination, seq, ack, flags, length = packet.tcp
        side = packet.from_airfrog
        connection = current.get(ends)
        opens = flags & (SYN | ACK) == SYN
        # A SYN with a new sequence number on the same ports opens another
        # connection.
        if connection is None or (opens and connection['isn'].get(side, seq) != seq):
            connection = current[ends] = {'isn': {}, 'packets': [], 'opener': None}
            found.append(connection)
        packet.connection = connection
        connection['packets'].append(packet)
        if opens and connection['opener'] is None:
            connection['opener'] = side
        if flags & SYN:
            if connection['isn'].get(side) == seq:
                add_note(packet, 'SYN sent again')
            connection['isn'][side] = seq
        numbers = 'seq %d' % ((seq - connection['isn'].get(side, 0)) & 0xffffffff)
        if flags & ACK:
            numbers += ' ack %d' % ((ack - connection['isn'].get(not side, 0)) & 0xffffffff)
        names = ' '.join(name for bit, name in FLAGS if flags & bit)
        packet.text = 'TCP %5d>%-5d %-11s %s len %d' % (source, destination, names, numbers, length)
    for connection in found:
        opener = connection['opener']
        if opener is None:
            continue
        if not any(p.from_airfrog != opener and p.tcp[5] & (SYN | RST) for p in connection['packets']):
            for p in connection['packets']:
                if p.tcp[5] & SYN:
                    add_note(p, 'SYN never answered')
    return found


def shorten(packets, limit):
    """packets without its middle, keeping up to limit of those with a note.
    None stands for each run left out, followed by its length."""
    head = limit // 2
    noted = [i for i, p in enumerate(packets) if p.note]
    if len(noted) > limit:
        noted = noted[:head] + noted[head - limit:]
    noted = set(noted)
    out = []
    left = 0
    for i, packet in enumerate(packets):
        if i < head or i >= len(packets) - (limit - head) or i in noted:
            if left:
                out.append((None, left))
                left = 0
            out.append((packet, 0))
        else:
            left += 1
    return out


def fit(chosen):
    """The chosen connections' lines, shortened until they fit, and the number
    of connections left out."""
    for limit in (CONNECTION_LINES, 40, 20, 12, 8, 4):
        shortened = [shorten(c['packets'], limit) for c in chosen]
        if sum(map(len, shortened)) <= CONNECTION_LINES:
            return shortened, 0
    # Connections without a note go first, the oldest first.
    order = sorted(range(len(shortened)), key=lambda i: (any(p and p.note for p, _ in shortened[i]), i))
    total = sum(map(len, shortened))
    dropped = set()
    for i in order:
        if total <= CONNECTION_LINES:
            break
        total -= len(shortened[i])
        dropped.add(i)
    return [s for i, s in enumerate(shortened) if i not in dropped], len(dropped)


def line(packet, offset):
    time = datetime.datetime.fromtimestamp(packet.time + offset, datetime.timezone.utc)
    return '%s %s Airfrog  %s%s' % (
        time.strftime('%H:%M:%S.%f')[:-3], 'from' if packet.from_airfrog else 'to  ',
        packet.text, '  <- ' + packet.note if packet.note else '')


def main(path, log=None):
    if not os.path.exists(path):
        print('There is no recording %s.' % path)
        return
    packets, cut = read(path)
    cut_text = 'The recording ends part way through a packet.'
    if not packets:
        print('%s has no packets.' % path)
        if cut:
            print(cut_text)
        return
    counts = None
    if log is not None and not os.path.exists(log):
        counts = 'There is no card log %s.' % log
    elif log is not None:
        events = read_log(log)
        counts = 'Sent to Airfrog: %d. Stored by the card: %d.' % (
            sum(not p.from_airfrog for p in packets), sum(e.stored for e in events))
        if not mark(packets, events):
            counts += " The card's log doesn't fit the recording at some packet lengths."
    found = connections(packets)
    end = packets[-1].time
    # QEMU's clock can differ from the host's, so the times are moved to put
    # the last packet at the file's last write.
    offset = os.path.getmtime(path) - end
    print('%d packets in %s. Times are UTC.' % (len(packets), path))
    if cut:
        print(cut_text)
    if counts:
        print(counts)
    chosen = [c for c in found if c['opener'] is not None and c['packets'][0].time >= end - WINDOW]
    shortened, dropped = fit(chosen)
    print('TCP connections opened in the last %d s: %d' % (WINDOW, len(chosen)))
    if dropped:
        print('... %d of them left out' % dropped)
    shown = set()
    for connection in shortened:
        for packet, left in connection:
            if packet:
                shown.add(packet)
                print(line(packet, offset))
            else:
                print('... %d packets of this connection left out' % left)
    rest = [p for p in packets[-LAST:] if p not in shown]
    print('Others of the last %d packets: %d' % (LAST, len(rest)))
    for packet in rest:
        print(line(packet, offset))


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    main(*sys.argv[1:])
