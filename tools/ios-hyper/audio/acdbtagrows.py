"""The rows (key values) each tag of the given subgraphs offers in Xiaomi's ACDB, and the CKV tables' keys and rows:
what a graph's TAGS and CKV can be set to. Reads only.
usage: acdbtagrows.py TAR SUBGRAPH..."""
import sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbtag import tags_of, tag_rows
from acdbcal import sg_cal_tables, ckv_table

data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
_, _, cs = chunks(data)
for sg in (int(a, 0) for a in sys.argv[2:]):
    for tag, lut in tags_of(data, cs, sg):
        nk, rows = tag_rows(data, cs, lut)
        print('%#x tag %#x: %d key(s), rows %s' % (sg, tag, nk, ' | '.join(str(list(r[:nk])) for r in rows[:12])))
    for cakt, cdlu in sg_cal_tables(data, cs, sg):
        keys, rows = ckv_table(data, cs, cakt, cdlu)
        print('%#x cal keys %s: rows %s' % (sg, [hex(k) for k in keys], ' | '.join(str(list(r[:len(keys)])) for r in rows[:12])))
