import sys
from pathlib import Path
from unittest import TestCase

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from project_sync import stage, rows, role


class Dashboard(TestCase):
    def setUp(self):
        self.issue = dict(state="OPEN", labels=dict(nodes=[]))

    def review(self, gate, merge="BLOCKED", description=""):
        status = dict(context="kumi/cross-review", state=gate, description=description)
        commit = dict(status=dict(contexts=[status]) if gate else None)
        pr = dict(isDraft=False, mergeStateStatus=merge, commits=dict(nodes=[dict(commit=commit)]),
                  labels=dict(nodes=[dict(name="review:passed")]))
        return stage(self.issue, pr)[0]

    def test_only_current_clean_pass_can_merge(self):
        self.assertEqual(self.review("SUCCESS", "CLEAN"), "可合併")
        for merge in ("BLOCKED", "UNKNOWN", "UNSTABLE", "BEHIND", "DIRTY"):
            self.assertNotEqual(self.review("SUCCESS", merge), "可合併")
        self.assertEqual(self.review(None, "CLEAN"), "待審查")
        self.assertEqual(self.review("FAILURE"), "待修正")
        self.assertEqual(self.review("FAILURE", description="Maintainer-only path changed"), "待確認")

    def test_gemini_owner_and_reviewer(self):
        for prefix in ("agent:", "review:"):
            self.assertEqual(role({prefix + "gemini"}, prefix), "Gemini")

    def test_issue_state(self):
        self.assertEqual(stage(self.issue, None)[0], "待開發")
        self.issue["labels"]["nodes"].append(dict(name="state:claimed"))
        self.assertEqual(stage(self.issue, None)[0], "開發中")
        self.issue.update(state="CLOSED", stateReason="COMPLETED")
        self.assertEqual(stage(self.issue, None)[0], "已完成")

    def test_reject_partial_result(self):
        with self.assertRaises(ValueError):
            rows(dict(totalCount=101, nodes=[]))
