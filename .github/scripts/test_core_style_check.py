#!/usr/bin/env python3
"""Exercise the acceptance gate itself: missing evidence must fail instead of borrowing another tile's records."""
import unittest
from core_style_check import WANT, check


def evidence(key="14/4823/6158"):
    sheet = "stylesheet default-1.styl sha1=ok ch1 9/16 ch20 10/16 ch21 11/16 ch30 16/16 nodes 1/1\n"
    base = (f"style [{key} base] zoom=14 polygons features=2 unmatched=1 invisible=0\n"
            f"style [{key} base] unmatched polygon attrs=3:19,5:2 count=1\n"
            f"tile scene [{key} base] ms=1 vertices=30 batches=4 rings=1 segments=0\n")
    roads = f"style [{key} roads] zoom=14 roads features=4 unmatched=0 invisible=0\n"
    for cls in (1, 4, 5):
        fill, casing = WANT[cls]
        roads += (f"style [{key} roads] road class={cls} features=1 fill=#ffffff casing=#ffffff "
                  f"z16 fill=#{fill} casing=#{casing}\n")
    roads += f"tile scene [{key} roads] ms=1 vertices=24 batches=4 rings=0 segments=3\n"
    return sheet, base, roads


class EvidenceCheck(unittest.TestCase):
    def test_complete_tiles_interleaved(self):
        sheet, base, roads = evidence()
        self.assertEqual(check(sheet + base + roads), 2)
        # two workers interleaving line by line must still pass
        b, r = base.splitlines(True), roads.splitlines(True)
        mixed = "".join(x for pair in zip(b + [""] * (len(r) - len(b)), r) for x in pair)
        self.assertEqual(check(sheet + mixed), 2)

    def test_reject_incomplete_or_contradictory_evidence(self):
        sheet, base, roads = evidence()
        good = sheet + base + roads
        invalid = ["", sheet, sheet + base, sheet + roads,
                   good.replace("rings=1", "rings=0"),
                   good.replace("attrs=3:19,5:2", "attrs="),
                   good.replace("roads features=4 unmatched=0", "roads features=4 unmatched=1"),
                   good.replace("style [14/4823/6158 base] unmatched polygon attrs=3:19,5:2 count=1\n", ""),
                   good.replace("attrs=3:19,5:2 count=1", "attrs=3:19,5:2 count=2"),
                   good.replace("z16 fill=#ffffff casing=#dadcdc", "z16 fill=#ffffff casing=#000000"),
                   good.replace("class=1 features=1", "class=1 features=5"),
                   good.replace("class=1 ", "class=9 "),
                   good.replace("ch20 10/16", "ch20 1/16"),
                   good.replace("tile scene [14/4823/6158 roads]", "tile scene [14/4823/6159 roads]")]
        for text in invalid:
            self.assertNotEqual(text, good, "negative fixture did not change its target")
            with self.subTest(text=text[:80]), self.assertRaises(AssertionError):
                check(text)


if __name__ == "__main__":
    unittest.main()
