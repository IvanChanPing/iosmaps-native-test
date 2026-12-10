#!/usr/bin/env python3
"""Exercise the acceptance gate itself: missing evidence must fail instead of borrowing another scene's records."""
import unittest
from core_style_check import WANT, check


def evidence():
    sheet = "stylesheet default-1.styl sha1=ok ch1 9/16 ch20 10/16 ch21 11/16 ch30 16/16 nodes 1/1\n"
    scene = ("style zoom=14 polygons features=2 unmatched=1 invisible=0 roads features=4 unmatched=0 invisible=0 "
             "base lines replaced=1\nstyle unmatched polygon attrs=3:19,5:2\n")
    for cls in (1, 4, 5):
        fill, casing = WANT[cls]
        scene += (f"style road class={cls} features=1 fill=#ffffff casing=#ffffff "
                  f"z16 fill=#{fill} casing=#{casing}\n")
    return sheet, scene + "scene ms=1 vertices=30 batches=4 rings=1 segments=3\n"


class EvidenceCheck(unittest.TestCase):
    def test_complete_scenes_and_classless_line(self):
        sheet, scene = evidence()
        self.assertEqual(check(sheet + scene), 1)
        self.assertEqual(check(sheet + scene + scene), 2)

    def test_reject_incomplete_or_contradictory_evidence(self):
        sheet, scene = evidence()
        invalid = ["", sheet, sheet + scene.replace("rings=1", "rings=0"),
                   sheet + scene.replace("attrs=3:19,5:2", "attrs="),
                   sheet + scene.replace("unmatched=0 invisible=0", "unmatched=1 invisible=0"),
                   sheet + scene + scene.replace("style unmatched polygon attrs=3:19,5:2\n", ""),
                   sheet + scene.replace("z16 fill=#ffffff casing=#dadcdc", "z16 fill=#ffffff casing=#000000"),
                   sheet + scene.replace("class=1 features=1", "class=1 features=5"),
                   sheet + scene.replace("class=1", "class=9"),
                   sheet.replace("ch20 10/16", "ch20 1/16") + scene]
        for text in invalid:
            self.assertNotEqual(text, sheet + scene, "negative fixture did not change its target")
            with self.subTest(text=text), self.assertRaises(AssertionError):
                check(text)


if __name__ == "__main__":
    unittest.main()
