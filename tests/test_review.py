import sys
from pathlib import Path
import subprocess
from unittest import TestCase
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import review


class PeerReview(TestCase):
    sha = '1' * 40
    session = 'claude-00000000-0000-4000-8000-000000000001'

    def comment(self, result="PASS", login="yoooche"):
        return dict(user=dict(login=login), body=f"Kumi peer review v1\nReviewer: {self.session}\n"
                    f"Reviewed-Commit: {self.sha}\nResult: {result}\n\nTests and findings")

    def test_cross_agent_only(self):
        self.assertFalse(review.allowed(21, 'dot', 'dot'))
        self.assertFalse(review.allowed(16, 'grok', 'dot'))
        self.assertTrue(review.allowed(16, 'grok', 'claude'))

    def test_fresh_head_or_different_session_requires_new_review(self):
        comments = [self.comment()]
        self.assertEqual(review.verdict(comments, self.session, self.sha), 'PASS')
        for owner, sha in ((None, self.sha), ('other', self.sha), (self.session, 'b'*40)):
            self.assertEqual(review.verdict(comments, owner, sha), 'PENDING')

    def test_foreign_or_missing_evidence(self):
        empty = self.comment()
        empty["body"] = empty["body"].split("\n\n")[0]
        self.assertEqual(review.verdict([empty, self.comment(login="visitor")], self.session,
                                        self.sha), 'PENDING')

    def test_latest_result_wins(self):
        comments = [self.comment(), self.comment("CHANGES_REQUESTED")]
        self.assertEqual(review.verdict(comments, self.session, self.sha), 'CHANGES_REQUESTED')

    def test_existing_lock_blocks_claim(self):
        with patch.object(review, 'context', return_value=({'head': {'sha': self.sha}}, 'grok')), \
             patch.object(review, 'api', side_effect=[{'tree': {'sha': 't'}}, {'sha': 'c'},
                          subprocess.CalledProcessError(1, 'gh')]), self.assertRaises(SystemExit):
            review.claim(16, 'claude')

    def test_cannot_submit_after_new_push(self):
        with patch.object(review, 'context', return_value=({'head': {'sha': 'new'}}, 'grok')), \
             patch.object(review, 'api') as api, self.assertRaises(SystemExit):
            review.submit(16, self.session, self.sha, "PASS", "ok")
        api.assert_not_called()
