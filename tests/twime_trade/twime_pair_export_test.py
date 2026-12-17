import os
import csv
import sys
from unittest.mock import patch
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts/twime'))
from ioc_pair import Contract, Selector, Decimal, frame
from cert_export import extract, export

A = Contract('TEST1','11',Decimal(1),'20270318')
B = Contract('TEST2','12',Decimal('.001'),'20270318')
DEFS = [dict(Symbol=c.symbol, SecurityID=c.security_id, CFI='FFXCSX', Step=str(c.step),
             Legs='', Events='7/20270318/', Low='1', High='200', Session='5', Status='17') for c in (A,B)]
BASE = 1797510000000
STATS = 'gaps=0 malformed=0 unknown=0 unsynced=0 snapshot_feed=left unknown_change=0 unknown_delete=0'
BOOK = '11 synced bid 100 x 5 | ask 108 x 5\n12 synced bid 10.001 x 9 | ask 10.003 x 6'
ORD = '11 synced active orders 10\n12 synced active orders 8'


def observe(s, n, book=BOOK, orders=ORD, defs=DEFS, stats=STATS):
    now = BASE + n*1000
    prefix = f'{now}\n{stats}\n'
    return s.observe(defs, BASE-1000, prefix+book, prefix+orders, now)


class TestPair(unittest.TestCase):
    def setUp(self):
        self.s = Selector([A,B], '5', BASE, BASE+60000)

    def test_files(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            f = root/'definitions.tsv'
            with f.open('w') as stream:
                writer = csv.DictWriter(stream, fieldnames=DEFS[0], delimiter='\t')
                writer.writeheader()
                writer.writerows(DEFS)
            os.utime(f, (BASE/1000, BASE/1000))
            log = root/'definitions.tsv.log'
            log.write_text('bad=0 total[0]=2 total[1]=2')
            for n in range(4):
                t = BASE+n*1000
                for name, body in [('book',BOOK), ('orders',ORD)]:
                    (root/(name+'.fast')).write_text(f'check {t}\n{STATS}\n{body}\n')
                with patch('ioc_pair.time.time_ns',return_value=t*1000000):
                    result = self.s.observe_files(f)
            self.assertEqual(result.contract,B)
            log.write_text('bad=0 total[0]=20 total[1]=2')
            with self.assertRaises(ValueError):
                Selector([A,B],'5',BASE,BASE+60000).observe_files(f)

    def test_session_and_prices(self):
        for i in range(3): observe(self.s,i)
        with self.assertRaises(ValueError): observe(self.s,3,BOOK.replace('10.003','10.009'))
        s = Selector([A,B],'1',BASE,BASE+60000)
        for i in range(4): self.assertIsNone(observe(s,i))
        self.assertIsNone(s.selected)
        with self.assertRaises(ValueError): Selector([A,A],'1',BASE,BASE+60000)

    def test_select_and_seal(self):
        for i in range(3):
            self.assertIsNone(observe(self.s, i))
        self.assertEqual(self.s.selected.plan('trial'), ('order trial t0 order-scripts/one.txt 12 1\n',
            'new B buy 10.008 ioc expect=filled\nnew S sell 9.996 ioc expect=filled\n'))
        self.assertEqual(observe(self.s, 3).contract, B)
        with self.assertRaises(ValueError): observe(self.s,4)

    def test_no_switch_or_retry(self):
        for i in range(3): observe(self.s,i)
        with self.assertRaises(ValueError): observe(self.s,3,BOOK.splitlines()[0])
        with self.assertRaises(ValueError): observe(self.s,4)

    def test_fallback(self):
        for i in range(4): result = observe(self.s,i,BOOK.replace('x 9','x 2'))
        self.assertEqual(result.contract, A)

    def test_repeated_frame(self):
        for n in (0,0,1): observe(self.s,n)
        self.assertIsNone(self.s.selected)

    def test_guardrails(self):
        for k in ('gaps','malformed','unknown','unsynced','unknown_change','unknown_delete'):
            with self.assertRaises(ValueError): observe(self.s,1,stats=STATS.replace(k+'=0',k+'=1'))
        for k,v in [('Symbol','OTHER'),('Step','0.01'),('Legs','legs'),('Events',''),('CFI','O')]:
            with self.assertRaises(ValueError): observe(self.s,1,defs=[DEFS[0],dict(DEFS[1],**{k:v})])
        for n in (-1,60):
            with self.assertRaises(ValueError): observe(self.s,n)
        with self.assertRaises(ValueError): frame(f'0\n{STATS}',3000)
        with self.assertRaises(ValueError): frame(f'1\n{STATS}',0)
        with self.assertRaises(ValueError): Selector([A],'5',BASE,BASE+200*86400000)

    def test_no_trade(self):
        for i in range(4):
            self.assertIsNone(observe(self.s,i,BOOK.replace('108','111').replace('10.003','10.0035')))
        self.assertIsNone(self.s.selected)

    def test_bad_last_check(self):
        for i in range(3): observe(self.s,i)
        with self.assertRaises(ValueError): observe(self.s,3,stats='')
        with self.assertRaises(ValueError): observe(self.s,4)


class TestExport(unittest.TestCase):
    msg = 'OUT Establish (blockLength=1, templateId=1, schemaId=1, version=1, Credentials="[REDACTED]")'
    def test_export(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = Path(d)/'source', Path(d)/'copy'
            src.write_text('endpoint_host=private\n'+self.msg+'\n')
            self.assertEqual(export(src,dst),1)
            self.assertEqual(dst.read_text(),self.msg[4:]+'\n')
            self.assertEqual(os.stat(dst).st_mode & 0o777,0o600)
            with self.assertRaises(FileExistsError): export(src,dst)

    def test_fail_closed(self):
        for bad in ['IN broken',self.msg.replace('[REDACTED]','secret'),self.msg[:-1]]:
            with self.assertRaises(ValueError): extract([self.msg,bad])

if __name__ == '__main__': unittest.main()
