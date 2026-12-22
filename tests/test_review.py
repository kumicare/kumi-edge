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

    def test_gemini_review_is_independent_and_revision_bound(self):
        self.assertTrue(review.allowed(42, "gemini", "claude"))
        self.assertTrue(review.allowed(42, "grok", "gemini"))
        self.assertFalse(review.allowed(42, "gemini", "gemini"))
        self.assertFalse(review.allowed(17, "grok", "gemini"))
        self.session = self.session.replace("claude-", "gemini-")
        comments = [self.comment()]
        self.assertEqual(review.verdict(comments, self.session, self.sha), "PASS")
        self.assertEqual(review.verdict(comments, self.session, "2" * 40), "PENDING")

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

    def test_protected_paths_require_current_maintainer_label_and_pass(self):
        for file in ({"filename": ".github/workflows/ci.yml"},
                     {"filename": "scripts/agent.py"},
                     {"filename": "new", "previous_filename": "scripts/review.py"}):
            with self.subTest(file=file):
                self.assertEqual(self.sync_status(file, '0'*40), 'failure')
                self.assertEqual(self.sync_status(file, self.sha), 'success')
                self.assertEqual(self.sync_status(file, self.sha, "CHANGES_REQUESTED"), 'failure')

    def test_regular_and_incomplete_file_lists(self):
        self.assertEqual(self.sync_status({"filename": "docs/test.md"}, "old"), "success")
        self.assertEqual(self.sync_status({"filename": "a"}, self.sha, count=101), "failure")

    def sync_status(self, file, approval, result="PASS", count=1):
        pr = dict(head=dict(sha=self.sha), changed_files=count, html_url="url",
                  labels=[dict(name="human:" + approval)])
        writes = []
        def api(path, data=None):
            if path.startswith("pulls/16/files?"):
                return [file]
            if path.startswith("issues/16/comments?"):
                return [self.comment(result)]
            if path == "statuses/" + self.sha:
                writes.append(data["state"])
        with patch.object(review, "context", return_value=(pr, "grok")), \
             patch.object(review, "reservation", return_value=self.session), \
             patch.object(review, "api", side_effect=api):
            review.sync(16)
        self.assertEqual(len(writes), 1)
        return writes[0]

    def test_existing_lock_blocks_claim(self):
        base = dict(ref="main", sha="trusted", repo=dict(full_name=review.REPO))
        with patch.object(review, 'context', return_value=({'head': {'sha': self.sha}, 'base': base}, 'grok')), \
             patch.object(review, 'api', side_effect=[{'tree': {'sha': 't'}}, {'sha': 'c'},
                          subprocess.CalledProcessError(1, 'gh')]) as api, self.assertRaises(SystemExit):
            review.claim(16, 'claude')
        self.assertEqual(api.call_args_list[0].args, ('git/commits/trusted',))
        commit = api.call_args_list[1].args[1]
        self.assertEqual(commit['tree'], 't')
        self.assertEqual(commit['parents'], [self.sha])

    def test_cannot_submit_after_new_push(self):
        with patch.object(review, 'context', return_value=({'head': {'sha': 'new'}}, 'grok')), \
             patch.object(review, 'api') as api, self.assertRaises(SystemExit):
            review.submit(16, self.session, self.sha, "PASS", "ok")
        api.assert_not_called()
