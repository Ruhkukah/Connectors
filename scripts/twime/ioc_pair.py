"""One-lot T0 IOC plan selection. No network, order submission or retry."""
from dataclasses import dataclass
from decimal import Decimal
import re
import csv
import time
from pathlib import Path
from datetime import datetime, timedelta, timezone


@dataclass(frozen=True)
class Contract:
    symbol: str
    security_id: str
    step: Decimal
    expiry: str  # YYYYMMDD, from the approved outright futures list


@dataclass(frozen=True)
class Pair:
    contract: Contract
    buy: Decimal
    sell: Decimal

    def plan(self, label):
        if not re.fullmatch(r'[a-z0-9-]+', label):
            raise ValueError('invalid plan label')
        return (f'order {label} t0 order-scripts/one.txt {self.contract.security_id} 1\n',
                f'new B buy {self.buy:f} ioc expect=filled\nnew S sell {self.sell:f} ioc expect=filled\n')


def frame(batch, now_ms, orders=False):
    """Parse one complete FAST 'check' block, without the leading 'check '."""
    lines = batch.splitlines()
    stamp = int(lines[0])
    if not 0 <= now_ms - stamp < 3000:
        raise ValueError('stale or future FAST check')
    stats = dict(re.findall(r'(\w+)=(\w+)', ' '.join(lines[1:12])))
    keys = ['gaps', 'malformed', 'unknown', 'unsynced']
    if orders:
        keys += ['unknown_change', 'unknown_delete']
    if stats.get('snapshot_feed') != 'left' or any(stats.get(k) != '0' for k in keys):
        raise ValueError('unhealthy FAST check')
    rows = {}
    for line in lines[1:]:
        match = re.fullmatch(r'\s*(\d+) synced (.+)', line)
        if match:
            sid, row = match.groups()
            if sid in rows:
                raise ValueError('duplicate FAST row')
            rows[sid] = row
    return stamp, rows


def candidates(approved, definitions, session, book, orders):
    # Input definitions must be a complete, fresh feed pair validated by the caller.
    if abs(book[0] - orders[0]) > 1500:
        raise ValueError('FAST snapshots too far apart')
    result = {}
    for c in approved:
        sid = c.security_id
        rows = [r for r in definitions if r['SecurityID'] == sid or r['Symbol'] == c.symbol]
        if len(rows) != 1 or not sid.isdigit() or int(sid) <= 0 or sid in result:
            raise ValueError('ambiguous contract binding')
        r = rows[0]
        if (r['Symbol'] != c.symbol or r['SecurityID'] != sid or r['Legs'].strip()
                or not r['CFI'].startswith('F') or f'7/{c.expiry}/' not in r['Events']
                or Decimal(r['Step']) != c.step or c.step <= 0):
            raise ValueError('contract definition mismatch')
        if r['Status'] != '17' or r['Session'].strip() != session:
            continue
        q = re.fullmatch(r'bid ([0-9.]+) x (\d+) \| ask ([0-9.]+) x (\d+)', book[1].get(sid, ''))
        active = re.fullmatch(r'active orders (\d+)', orders[1].get(sid, ''))
        if not q or not active or int(active[1]) < 2:
            continue
        bid, ask = Decimal(q[1]), Decimal(q[3])
        depth = min(int(q[2]), int(q[4]))
        tick = c.step
        if not (bid > 0 and bid < ask and bid % tick == ask % tick == 0 and depth >= 3
                and ask - bid <= 10 * tick and Decimal(r['Low']) < bid - 5 * tick
                and ask + 5 * tick < Decimal(r['High'])):
            continue
        result[sid] = ((ask - bid) / tick, -depth, bid, ask)
    return result


def choose(samples, approved):
    """Require three different consecutive healthy frames for the same instrument."""
    if len(samples) != 3:
        return None
    for (a, b, _), (x, y, _) in zip(samples, samples[1:]):
        if not (0 < x-a <= 2500 and 0 < y-b <= 2500):
            return None
    common = set.intersection(*(set(rows) for _, _, rows in samples))
    if not common:
        return None
    last = samples[-1][2]
    sid = min(common, key=lambda k: (last[k][:2], k))
    c, = [c for c in approved if c.security_id == sid]
    _, _, bid, ask = last[sid]
    return Pair(c, ask + 5*c.step, bid - 5*c.step)


def recheck(pair, current):
    """Revalidate the sealed instrument and both limits. Never switch after sealing."""
    row = current.get(pair.contract.security_id)
    if row is None:
        return False
    _, _, bid, ask = row
    cap = 10 * pair.contract.step
    return ask <= pair.buy <= ask + cap and bid - cap <= pair.sell <= bid


def sample(approved, definitions, session, book_batch, order_batch, now_ms, definitions_ms):
    if not 0 <= now_ms - definitions_ms < 600000 or not session or not approved:
        raise ValueError('missing scope or stale definitions')
    book = frame(book_batch, now_ms)
    orders = frame(order_batch, now_ms, orders=True)
    return book[0], orders[0], candidates(approved, definitions, session, book, orders)


class Selector:
    """One instance per approved window. Caller owns the durable attempt and account gates."""
    def __init__(self, approved, session, start_ms, end_ms):
        self.approved = tuple(approved)
        date = datetime.fromtimestamp(end_ms / 1000, timezone(timedelta(hours=3))).strftime('%Y%m%d')
        if (len({c.security_id for c in self.approved}) != len(self.approved)
                or len({c.symbol for c in self.approved}) != len(self.approved)):
            raise ValueError('duplicate contract')
        if not self.approved or start_ms >= end_ms or any(
                not re.fullmatch(r'[0-9]{8}', c.expiry) or c.expiry <= date
                or not re.fullmatch(r'[1-9][0-9]*', c.security_id) for c in self.approved):
            raise ValueError('invalid scope or expiring contract')
        self.session = session
        self.start, self.end = start_ms, end_ms
        self.history = []
        self.selected = None
        self.used = False

    def observe(self, definitions, definitions_ms, book, orders, now_ms):
        if self.used or not self.start <= now_ms < self.end:
            self.used = True
            raise ValueError('closed window')
        try:
            item = sample(self.approved, definitions, self.session, book, orders, now_ms, definitions_ms)
            if min(item[:2]) < max(self.start, definitions_ms):
                raise ValueError('quote predates window or definitions')
        except Exception:
            self.used = self.selected is not None
            self.history.clear()
            raise
        if self.selected:
            # Final check must use a different book and order-log frame.
            old = self.history[-1]
            if not all(0 < item[i] - old[i] <= 2500 for i in (0, 1)) or not recheck(self.selected, item[2]):
                self.used = True
                raise ValueError('sealed quote lost')
            self.used = True
            return self.selected
        self.history = (self.history + [item])[-3:]
        self.selected = choose(self.history, self.approved)
        return None

    def observe_files(self, definitions_file):
        """Use completed definitions and the two pinned receiver files in the same folder."""
        path = Path(definitions_file)
        try:
            stats = dict(re.findall(r'(bad|total\[[01]\])=(\d+)\b', Path(str(path)+'.log').read_text()))
            with path.open(errors='replace') as f:
                rows = list(csv.DictReader(f, delimiter='\t'))
            if (not rows or stats.get('bad') != '0' or
                    any(stats.get(k) != str(len(rows)) for k in ('total[0]', 'total[1]'))):
                raise ValueError('incomplete definitions')
            batches = []
            for name in ('book.fast', 'orders.fast'):
                with (path.parent/name).open('rb') as f:
                    f.seek(max(0, f.seek(0, 2)-131072))
                    _, marker, batch = f.read().rpartition(b'check ')
                    if not marker or not batch.endswith(b'\n'):
                        raise ValueError('incomplete FAST snapshot')
                    batches.append(batch.decode())
        except Exception:
            self.used = True
            raise
        return self.observe(rows, path.stat().st_mtime_ns//1000000, *batches, time.time_ns()//1000000)
