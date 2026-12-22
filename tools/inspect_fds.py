"""Read a Linux process FD snapshot even when the HTTP endpoint is unavailable."""
import argparse
from collections import Counter
from pathlib import Path


def snapshot(pid, port):
    root = Path('/proc') / str(pid)
    fds = {}
    for entry in (root / 'fd').iterdir():
        try:
            fds[int(entry.name)] = str(entry.readlink())
        except FileNotFoundError:
            continue  # transient FD
    sockets = Counter(target[8:-1] for target in fds.values() if target.startswith('socket:['))
    print('open', len(fds), 'max_fd', max(fds, default=-1),
          'free_under_1024', 1024 - sum(fd < 1024 for fd in fds),
          'socket_fds', sum(sockets.values()))
    for line in (root / 'limits').read_text().splitlines():
        if line.startswith('Max open files'):
            print(line)
    counts = Counter()
    for proto in ('tcp', 'tcp6', 'unix'):
        try:
            table = (root / 'net' / proto).open(errors='replace')
        except FileNotFoundError:
            continue
        with table:
            next(table, None)
            for line in table:
                fields = line.split()
                inode = fields[6 if proto == 'unix' else 9]
                n = sockets.pop(inode, 0)
                if not n:
                    continue
                if proto == 'unix':
                    counts['unix'] += n
                    continue
                local, remote = [int(x.split(':')[-1], 16) for x in fields[1:3]]
                state = {'01': 'ESTABLISHED', '08': 'CLOSE_WAIT',
                         '0A': 'LISTEN'}.get(fields[3], fields[3])
                direction = f'in:{local}' if local == port else f'to:{remote}'
                counts[f'{proto} {direction} {state}'] += n
    for key, n in counts.most_common():
        print(key, n)
    print('other_or_changed', sum(sockets.values()))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pid', type=int)
    parser.add_argument('--port', type=int, default=8080, help='REST listen port')
    args = parser.parse_args()
    snapshot(args.pid, args.port)
