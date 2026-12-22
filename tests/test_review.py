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
        self.assertTrue(review.allowed("gemini", "claude"))
        self.assertTrue(review.allowed("grok", "gemini"))
        self.assertFalse(review.allowed("gemini", "gemini"))
        self.session = self.session.replace("claude-", "gemini-")
        comments = [self.comment()]
        self.assertEqual(review.verdict(comments, self.session, self.sha), "PASS")
        self.assertEqual(review.verdict(comments, self.session, "2" * 40), "PENDING")

    def test_cross_agent_only(self):
        for author in review.AGENTS:
            for agent in review.AGENTS:
                self.assertEqual(review.allowed(author, agent), author != agent)
        self.assertFalse(review.allowed('grok', 'stranger'))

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

    def test_sensitive_paths_warn_but_still_need_a_pass(self):
        for file in ({"filename": ".github/workflows/ci.yml"},
                     {"filename": "scripts/project_sync.py"},
                     {"filename": "new", "previous_filename": "scripts/review.py"}):
            with self.subTest(file=file):
                for result, state in (("PASS", "success"), ("CHANGES_REQUESTED", "failure"),
                                      ("UNKNOWN", "pending")):
                    status = self.sync_status(file, result)
                    self.assertEqual(status["state"], state)
                    self.assertIn("SENSITIVE", status["description"])
                    self.assertLessEqual(len(status["description"]), 140)

    def test_regular_and_incomplete_file_lists(self):
        status = self.sync_status({"filename": "docs/scripts/test.md"})
        self.assertEqual(status["state"], "success")
        self.assertNotIn("SENSITIVE", status["description"])
        self.assertEqual(self.sync_status({"filename": "a"}, count=101)["state"], "failure")

    def sync_status(self, file, result="PASS", count=1):
        pr = dict(head=dict(sha=self.sha), changed_files=count, html_url="url", labels=[])
        writes = []
        def api(path, data=None):
            if path.startswith("pulls/16/files?"):
                return [file]
            if path.startswith("issues/16/comments?"):
                return [self.comment(result)]
            if path == "statuses/" + self.sha:
                writes.append(data)
        with patch.object(review, "context", return_value=(pr, "grok")), \
             patch.object(review, "reservations", return_value=[self.session]), \
             patch.object(review, "api", side_effect=api):
            review.sync(16)
        self.assertEqual(len(writes), 1)
        return writes[0]

    def github(self, comments=(), author="grok"):
        """In-memory refs and commits, so takeover runs its real lock logic."""
        self.refs, self.commits, self.statuses = {}, {}, []
        pr = dict(head=dict(sha=self.sha), html_url="url", changed_files=1, labels=[],
                  base=dict(ref="main", sha="trusted", repo=dict(full_name=review.REPO)))
        def api(path, data=None, method=None):
            if path == "git/commits/trusted":
                return dict(tree=dict(sha="t"))
            if path == "git/commits":
                sha = "c%d" % len(self.commits)
                self.commits[sha] = dict(message=data["message"], tree=data["tree"],
                                         parents=[dict(sha=p) for p in data["parents"]])
                return dict(sha=sha)
            if path.startswith("git/commits/"):
                return self.commits[path.rsplit("/", 1)[1]]
            if path == "git/refs":
                if data["ref"] in self.refs:
                    raise subprocess.CalledProcessError(1, "gh")
                self.refs[data["ref"]] = data["sha"]
                return {}
            if path.startswith("git/matching-refs/"):
                prefix = "refs/" + path.split("/", 2)[2].split("?")[0]
                return [dict(ref=r, object=dict(sha=s)) for r, s in sorted(self.refs.items(), reverse=True)
                        if r.startswith(prefix)]
            if path.startswith("issues/16/comments?"):
                return list(comments)
            if path == "issues/16/comments":
                comments.append(dict(user=dict(login=review.LOGIN), body=data["body"]))
                return dict(html_url="url")
            if path.startswith("pulls/16/files?"):
                return [dict(filename="docs/a.md")]
            if path.startswith("statuses/"):
                self.statuses.append(data["state"])
        for name, value in (("context", dict(return_value=(pr, author))), ("api", dict(side_effect=api))):
            mock = patch.object(review, name, **value)
            mock.start()
            self.addCleanup(mock.stop)

    def test_takeover_replaces_the_session_on_the_same_revision(self):
        comments = []
        self.github(comments)
        review.claim(16, "codex")
        old = review.reservation(16, self.sha)
        review.takeover(16, "claude")
        new = review.reservation(16, self.sha)
        self.assertTrue(new.startswith("claude-"))
        self.assertEqual(review.reservations(16, self.sha), [old, new])
        self.assertTrue(all(c["parents"] == [dict(sha=self.sha)] and c["tree"] == "t"
                            for c in self.commits.values()))
        with self.assertRaises(SystemExit):
            review.submit(16, old, self.sha, "PASS", "late")
        self.assertEqual(comments, [])
        review.submit(16, new, self.sha, "PASS", "ok")
        self.assertEqual(self.statuses[-1], "success")

    def test_takeover_order_beyond_nine_rounds(self):
        self.github([])
        review.claim(16, "codex")
        for _ in range(10):
            review.takeover(16, "gemini")
        review.takeover(16, "claude")
        self.assertEqual(len(review.reservations(16, self.sha)), 12)
        self.assertTrue(review.reservation(16, self.sha).startswith("claude-"))

    def test_takeover_needs_a_claim_and_a_non_author(self):
        self.github([])
        with self.assertRaises(SystemExit):
            review.takeover(16, "claude")
        review.claim(16, "codex")
        for agent in ("grok", "stranger"):
            with self.assertRaises(SystemExit):
                review.takeover(16, agent)
        self.assertEqual(len(self.refs), 1)

    def test_no_takeover_after_a_verdict(self):
        for result in ("PASS", "CHANGES_REQUESTED"):
            with self.subTest(result=result):
                self.github([])
                review.claim(16, "codex")
                review.submit(16, review.reservation(16, self.sha), self.sha, result, "report")
                with self.assertRaises(SystemExit):
                    review.takeover(16, "claude")
                self.assertEqual(len(self.refs), 1)

    def test_changes_requested_during_a_takeover_race_is_kept(self):
        comments = []
        self.github(comments)
        review.claim(16, "codex")
        self.session = review.reservation(16, self.sha)
        review.takeover(16, "claude")
        comments.append(self.comment("CHANGES_REQUESTED"))
        review.submit(16, review.reservation(16, self.sha), self.sha, "PASS", "ok")
        self.assertEqual(self.statuses[-1], "failure")

    def test_late_pass_from_a_replaced_session_does_not_count(self):
        comments = []
        self.github(comments)
        review.claim(16, "codex")
        self.session = review.reservation(16, self.sha)
        review.takeover(16, "claude")
        comments.append(self.comment("PASS"))
        review.sync(16)
        self.assertEqual(self.statuses[-1], "pending")

    def test_simultaneous_takeovers_have_one_winner(self):
        self.github([])
        review.claim(16, "codex")
        stale = review.reservations(16, self.sha)
        review.takeover(16, "claude")
        with patch.object(review, "reservations", return_value=stale), self.assertRaises(SystemExit):
            review.takeover(16, "gemini")
        self.assertTrue(review.reservation(16, self.sha).startswith("claude-"))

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
