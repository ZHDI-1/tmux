"""Observer, schedule and independent causal oracle negative fixtures."""
import unittest

from harness.protocol import foreground, record, scored_quantile, tail_intervals
from harness.vt import ReferenceVT


def check_commits(required, observed, edges):
    """Validate against independent delivered ranges and operation completions."""
    cursors={}
    for event in observed:
        if event[0] != "bytes":
            continue
        _,pane,start,end=event
        if start != cursors.get(pane,0) or end<=start:
            raise ValueError(("gap or overlap",event))
        cursors[pane]=end
    if cursors != required:
        raise ValueError(("input coverage",cursors,required))
    order={row[1]:i for i,row in enumerate(observed) if row[0]=="operation"}
    if any(left not in order or right not in order or order[left]>=order[right]
           for left,right in edges):
        raise ValueError(("causal order",order,edges))


class BenchTests(unittest.TestCase):
    def test_schedule_and_records(self):
        self.assertEqual([t for t,_ in list(foreground(256,1))[:4]],
          [31258939,160508727,258672803,322044633])
        self.assertEqual(len(record(0,0)),64)
        self.assertEqual(len(record(127,36581)),64)

    def test_synchronization_staging(self):
        vt=ReferenceVT(60,8,timeout_ns=100)
        frames=[]
        callback=lambda p:frames.append((p,vt.text()))
        try:
            vt.ingest(b"\x1b[?20",0,0,callback)
            vt.ingest(b"26h\x1b[?2026hACK-hidden",1,1,callback)
            vt.ingest(b"\r\x1b[2K\x1b[?2026l",2,2,callback)
            self.assertFalse(any(b"ACK-hidden" in content for _,content in frames))
            vt.ingest(b"\x1b[?2026hACK",3,3,callback)
            vt.ingest(b"-real",4,4,callback)
            vt.advance(104,callback)
            point,content=frames[-1]
            self.assertIn(b"ACK-real",content)
            self.assertEqual((point.timer_event_id,point.batch_id,point.time_ns),(1,4,103))
        finally:
            vt.close()

    def test_ack_uses_screen_cells(self):
        vt=ReferenceVT(50,8)
        frames=[]
        cb=lambda p:frames.append((p.batch_id,vt.text()))
        try:
            vt.ingest(b"\x1b[3;1HACK-",0,0,cb)
            vt.ingest(b"\x1b[3;5H001\x1b[4;1HACK-002",1,1,cb)
            self.assertIn(b"ACK-001",frames[-1][1])
            self.assertIn(b"ACK-002",frames[-1][1])
        finally:
            vt.close()

    def test_injected_delay_includes_full_denominator(self):
        events=[]
        for i in range(1000):
            at=i*100_000_000
            events.append(dict(scheduled_ns=at,visible_ns=at+(81_000_000 if i%20==0 else 1_000_000),
                 deadline_ns=at+1_000_000_000,observed_until_ns=at+1_000_000_000))
        self.assertEqual(scored_quantile(events,.99),81)
        self.assertEqual(tail_intervals(events,50_000_000),(50,31))
        for n in range(12):
            events[n]["visible_ns"]=None
        self.assertIsNone(scored_quantile(events,.99))

    def test_independent_coverage_and_order(self):
        events=[("bytes",0,0,10),("operation","resize"),("operation","freeze")]
        check_commits({0:10},events,[("resize","freeze")])
        with self.assertRaises(ValueError):
            check_commits({0:10},events[1:],[("resize","freeze")])
        with self.assertRaises(ValueError):
            check_commits({0:10},events[:1]+events[:0:-1],[("resize","freeze")])


if __name__=="__main__":
    unittest.main()

