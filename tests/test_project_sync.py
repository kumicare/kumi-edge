from contextlib import redirect_stdout
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from unittest import TestCase, mock, skipUnless

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from agent import AGENTS, MILESTONE
import project_sync
from project_sync import ROLES, gh, role, rows, stage, sync

SENSITIVE = "PR #1 / grok / passed / SENSITIVE FILES: inspect diff before merge"
TOKEN = "synthetic-project-token"


def page(*nodes):
    return dict(totalCount=len(nodes), nodes=list(nodes))


def tags(*names):
    return page(*(dict(name=name) for name in names))


def pull(gate="SUCCESS", description="PR #1 / grok / passed", checks="SUCCESS", runs=1, **values):
    status = dict(context="kumi/cross-review", state=gate, description=description)
    commit = dict(status=dict(contexts=[status]) if gate else None,
                  statusCheckRollup=dict(state=checks, contexts=dict(checkRunCount=runs)))
    return dict(dict(number=1, isDraft=False, mergeable="MERGEABLE", behind=0, headRefOid="a" * 40,
                     headRefName="agent/1", isCrossRepository=False, labels=tags("review:passed"),
                     commits=dict(nodes=[dict(commit=commit)])), **values)


class Stage(TestCase):
    def setUp(self):
        self.issue = dict(state="OPEN", labels=tags())

    def show(self, *args, **values):
        return stage(self.issue, pull(*args, **values))

    def test_only_current_clean_pass_can_merge(self):
        self.assertEqual(self.show(), ("可合併", "等待人工合併"))
        for values in (dict(mergeable="UNKNOWN"), dict(mergeable="CONFLICTING"), dict(behind=2),
                       dict(checks="PENDING"), dict(checks="FAILURE"), dict(runs=0),
                       dict(gate=None), dict(gate="PENDING")):
            with self.subTest(values):
                self.assertNotEqual(self.show(**values)[0], "可合併")

    def test_review_states(self):
        self.assertEqual(self.show(None)[0], "待審查")
        self.assertEqual(self.show("PENDING", "PR #1 / grok / pending")[0], "待審查")
        self.assertEqual(self.show("FAILURE", "PR #1 / grok / changes-requested"),
                         ("待修正", "依 Review 意見修正"))
        self.assertEqual(self.show("FAILURE", "Incomplete file list")[0], "待確認")
        self.assertEqual(self.show("PENDING", checks="FAILURE"), ("待修正", "檢查 CI"))

    def test_behind_or_conflict_keeps_the_review_signal(self):
        for values, action in ((dict(behind=3), "更新 main"),
                               (dict(mergeable="CONFLICTING", behind=3), "解決衝突")):
            with self.subTest(action):
                state, note = self.show("FAILURE", "Incomplete file list", **values)
                self.assertEqual(state, "待確認")
                self.assertIn(action, note)
                state, note = self.show("FAILURE", "PR #1 / grok / changes-requested", **values)
                self.assertEqual((state, note), ("待修正", "依 Review 意見修正；" + action))
                state, note = self.show("SUCCESS", SENSITIVE, **values)
                self.assertEqual(state, "待修正")
                self.assertIn(action + "；需重新 Review", note)
                self.assertIn("敏感檔案", note)
                self.assertEqual(self.show("PENDING", **values), ("待修正", action))

    def test_sensitive_files_warn_without_blocking(self):
        state, note = self.show("SUCCESS", SENSITIVE)
        self.assertEqual(state, "可合併")
        self.assertIn("敏感檔案", note)

    def test_missing_commit_waits_for_review(self):
        self.assertEqual(self.show(commits=dict(nodes=[]))[0], "待審查")

    def test_issue_without_pr(self):
        self.assertEqual(stage(self.issue, None)[0], "待開發")
        self.issue["labels"] = tags("state:claimed")
        self.assertEqual(stage(self.issue, None)[0], "開發中")
        for reason, state in (("COMPLETED", "已完成"), ("NOT_PLANNED", "待確認"),
                              ("DUPLICATE", "待確認")):
            self.issue.update(state="CLOSED", stateReason=reason)
            self.assertEqual(stage(self.issue, None)[0], state)

    def test_every_agent_has_a_name(self):
        for agent in {*AGENTS, "codex", "claude", "grok", "gemini", "dot"}:
            for prefix in ("agent:", "review:"):
                self.assertEqual(role({prefix + agent}, prefix), ROLES[agent])

    def test_reject_partial_result(self):
        with self.assertRaises(ValueError):
            rows(dict(totalCount=101, nodes=[]))
        self.issue["labels"]["totalCount"] = 41
        with self.assertRaises(ValueError):
            stage(self.issue, None)

    @skipUnless((ROOT / "scripts/review.py").exists(), "review gate is not on this base")
    def test_status_texts_match_the_review_gate(self):
        source = (ROOT / "scripts/review.py").read_text()
        self.assertIn(f'description = "{project_sync.INCOMPLETE}"', source)
        self.assertIn(project_sync.SENSITIVE, source)


class FakeGitHub:
    """Answers gh calls and records which token each call would use."""

    def __init__(self, issues, prs, items, behind=0):
        names = ("Status", "開發 Agent", "審查 Agent", "進度摘要")
        states = ("待開發", "開發中", "待審查", "待修正", "待確認", "可合併", "已完成")
        fields = [dict(id=name, name=name) for name in names]
        fields[0]["options"] = [dict(id=state, name=state) for state in states]
        self.board = dict(id=project_sync.PROJECT, public=False, fields=page(*fields),
                          items=page(*items))
        self.repo = dict(milestone=dict(issues=page(*issues)), pullRequests=page(*prs))
        self.behind = behind
        self.calls = []

    def __call__(self, cmd, env, capture_output, input=None):
        query = json.loads(input)["query"] if input else cmd[2]
        self.calls.append((query, env.get("GH_TOKEN")))
        assert "PROJECT_SYNC_TOKEN" not in env
        if not input:
            result = dict(behind_by=self.behind)
        elif query.startswith("mutation"):
            result = dict(data={key: dict(item=dict(id="new-" + key))
                                for key in re.findall(r"(x\d+):", query)})
        elif "organization(" in query:
            result = dict(data=dict(organization=dict(projectV2=self.board)))
        else:
            result = dict(data=dict(repository=self.repo))
        return subprocess.CompletedProcess(cmd, 0, json.dumps(result).encode(), b"")


class Sync(TestCase):
    def run_sync(self, fake):
        output = io.StringIO()
        with mock.patch.dict(os.environ, GH_TOKEN="read", PROJECT_SYNC_TOKEN=TOKEN), \
                mock.patch("project_sync.subprocess.run", fake), redirect_stdout(output):
            sync()
        self.assertNotIn(TOKEN, output.getvalue())
        return output.getvalue()

    def issue(self, number, agent):
        return dict(id=f"I{number}", number=number, state="OPEN", stateReason=None,
                    labels=tags("state:review", "agent:" + agent))

    def item(self, number, **fields):
        values = [dict(field=dict(name=key), **{"name" if key == "Status" else "text": value})
                  for key, value in fields.items()]
        return dict(id=f"P{number}", content=dict(id=f"I{number}"), fieldValues=page({}, *values))

    def test_several_open_issues_with_separate_tokens(self):
        done = {"Status": "待修正", "開發 Agent": "Gemini", "審查 Agent": "Codex",
                "進度摘要": "PR #8 · 更新 main；需重新 Review"}
        fake = FakeGitHub([self.issue(1, "claude"), self.issue(2, "gemini")],
                          [pull(number=7, labels=tags("review:grok")),
                           pull(number=8, headRefName="agent/2", labels=tags("review:codex")),
                           pull(number=9, headRefName="agent/2", isCrossRepository=True)],
                          [self.item(2, **done)], behind=4)
        self.assertEqual(self.run_sync(fake), "2 issues, 1 added, 4 fields updated\n")
        for query, token in fake.calls:
            project = "projectV2" in query or "ProjectV2" in query
            self.assertEqual(token, TOKEN if project else "read", query)
        edits = fake.calls[-1][0]
        self.assertNotIn('itemId:"P2"', edits)
        for value in ("Claude Code", "Grok Bot", "PR #7 · 更新 main；需重新 Review"):
            self.assertIn(json.dumps(value), edits)

    def test_reads_the_milestone_that_agents_can_claim(self):
        fake = FakeGitHub([self.issue(1, "dot")], [], [])
        self.run_sync(fake)
        work = next(query for query, _ in fake.calls if "repository(" in query)
        self.assertIn(f"milestone(number:{MILESTONE})", work)

    def test_runs_isolated_like_the_workflow(self):
        code = ("import runpy; "
                f"print(runpy.run_path({str(ROOT / 'scripts/project_sync.py')!r})['MILESTONE'])")
        result = subprocess.run([sys.executable, "-I", "-c", code], capture_output=True, text=True)
        self.assertEqual((result.stdout.strip(), result.stderr), (str(MILESTONE), ""))

    def test_never_writes_to_a_public_or_unknown_board(self):
        for change in (dict(public=True), dict(id="other")):
            fake = FakeGitHub([self.issue(1, "dot")], [], [])
            fake.board.update(change)
            with self.assertRaises(ValueError):
                self.run_sync(fake)
            self.assertEqual(len(fake.calls), 1)

    def test_hidden_board_reports_a_refused_token(self):
        fake = FakeGitHub([], [], [])
        fake.board = None
        with self.assertRaisesRegex(RuntimeError, "refused the project token"):
            self.run_sync(fake)

    def test_truncated_field_values_stop_the_sync(self):
        item = self.item(1)
        item["fieldValues"]["totalCount"] = 26
        with self.assertRaises(ValueError):
            self.run_sync(FakeGitHub([self.issue(1, "dot")], [], [item]))


class Errors(TestCase):
    def failure(self, code, stdout, stderr=b"", project=False):
        result = subprocess.CompletedProcess([], code, stdout.encode(), stderr)
        with mock.patch("project_sync.subprocess.run", return_value=result), \
                self.assertRaises(RuntimeError) as caught:
            gh("graphql", data={}, project=project)
        return str(caught.exception)

    def test_reason_is_kept_short(self):
        error = dict(type="FORBIDDEN", path=["organization", "projectV2"], message="No\naccess" * 99)
        reason = self.failure(1, json.dumps(dict(data=None, errors=[error])))
        self.assertIn("FORBIDDEN organization.projectV2 No access", reason)
        self.assertLess(len(reason), 240)
        self.assertIn("Bad credentials", self.failure(1, '{"message":"Bad credentials"}'))
        self.assertIn("gh exit 1: connection reset", self.failure(1, "", b"connection\nreset\n"))
        self.failure(0, json.dumps(dict(data={}, errors=[error])))

    def test_refused_project_token_is_named_without_its_value(self):
        errors = [json.dumps(dict(data=None, errors=[dict(type=kind, message="no")]))
                  for kind in ("FORBIDDEN", "INSUFFICIENT_SCOPES", "NOT_FOUND")]
        errors += [json.dumps(dict(message="no", status=status)) for status in ("401", "403")]
        for body in errors:
            with self.subTest(body), mock.patch.dict(os.environ, PROJECT_SYNC_TOKEN=TOKEN):
                reason = self.failure(1, body, project=True)
                self.assertIn(project_sync.REFUSED, reason)
                self.assertNotIn(TOKEN, reason)
                self.assertNotIn(project_sync.REFUSED, self.failure(1, body))
        self.assertNotIn(project_sync.REFUSED, self.failure(1, "", b"timeout", project=True))


class Workflow(TestCase):
    def test_token_reaches_one_step_and_actions_are_pinned(self):
        text = (ROOT / ".github/workflows/project-sync.yml").read_text()
        steps = text.split("\n    steps:\n")[1].split("      - ")[1:]
        value = "${{ secrets.PROJECT_SYNC_TOKEN }}"
        self.assertEqual([value in step for step in steps], [False] * (len(steps) - 1) + [True])
        self.assertEqual(text.count("secrets."), 2)
        self.assertIn("${{ secrets.PROJECT_SYNC_TOKEN != '' }}", steps[0])
        for step in steps[1:]:
            self.assertIn("if: steps.setup.outputs.ready == 'true'", step)
        for action in re.findall(r"- uses: (\S+)", text):
            self.assertRegex(action, r"@[0-9a-f]{40}$")
        self.assertNotRegex(text, r": write|pull_request")
