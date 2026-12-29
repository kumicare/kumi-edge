from unittest import TestCase
from unittest.mock import patch
from scripts import agent


class Coordination(TestCase):
    def setUp(self):
        self.owner = "dot-00000000-0000-4000-8000-000000000001"
        self.item = dict(number=4, milestone={"number": agent.MILESTONE}, state="open", body="Scope: src/*\nDepends: #1",
                         assignees=[], labels=[dict(name="cloud"), dict(name="state:ready")])

    def test_gemini_claim_and_exclusion(self):
        uid = "00000000-0000-4000-8000-000000000001"
        owner = "gemini-" + uid
        claimed = dict(self.item, body=self.item["body"] + "\n\nOwner: " + owner,
                       labels=[dict(name=t) for t in ("cloud", "state:claimed", "agent:gemini")],
                       assignees=[dict(login=agent.LOGIN)])
        with patch.object(agent.uuid, "uuid4", return_value=uid), patch.object(
                agent, "api", side_effect=[self.item, dict(state="closed", state_reason="completed"),
                                           {"object": {"sha": "base"}}, {}, self.item, claimed]) as api:
            agent.claim(4, "gemini")
        self.assertEqual(api.call_args_list[3].args,
                         ("git/refs", {"ref": "refs/heads/agent/4", "sha": "base"}))
        payload = api.call_args_list[-1].args[1]
        self.assertIn("agent:gemini", payload["labels"])
        self.assertEqual(agent.field(payload["body"], "Owner"), owner)
        agent.validate_owner(claimed, owner)
        with self.assertRaises(SystemExit):
            agent.eligible(claimed)

    def test_other_milestones_cannot_be_claimed(self):
        for milestone in ({"number": agent.MILESTONE - 1}, {"number": agent.MILESTONE + 1}, None):
            with patch.object(agent, "api", return_value=dict(self.item, milestone=milestone)) as api, \
                    self.assertRaisesRegex(SystemExit, "Not a ready issue of milestone"):
                agent.claim(4, "dot")
            self.assertEqual(api.call_count, 1)

    def test_milestone_change_during_claim_stops_before_assignment(self):
        for milestone in ({"number": agent.MILESTONE + 1}, None):
            with patch.object(agent, "api", side_effect=[
                self.item, dict(state="closed", state_reason="completed"), {"object": {"sha": "base"}}, {},
                dict(self.item, milestone=milestone)
            ]) as api, self.assertRaisesRegex(SystemExit, "reconcile"):
                agent.claim(4, "dot")
            self.assertEqual(api.call_count, 5)
            self.assertNotIn("PATCH", [arg for call in api.call_args_list for arg in call.args])

    def test_milestone_change_during_assignment_is_not_confirmed(self):
        uid = "00000000-0000-4000-8000-000000000001"
        claimed = dict(self.item, body=self.item["body"] + "\n\nOwner: dot-" + uid,
                       labels=[dict(name=t) for t in ("cloud", "state:claimed", "agent:dot")],
                       assignees=[dict(login=agent.LOGIN)])
        for milestone in ({"number": agent.MILESTONE - 1}, None):
            with patch.object(agent.uuid, "uuid4", return_value=uid), patch.object(agent, "api", side_effect=[
                self.item, dict(state="closed", state_reason="completed"), {"object": {"sha": "base"}}, {},
                self.item, dict(claimed, milestone=milestone)
            ]), patch("builtins.print") as output, \
                    self.assertRaisesRegex(SystemExit, "reconcile agent/4 and the assignment dot-" + uid):
                agent.claim(4, "dot")
            self.assertNotIn("Claim confirmed", str(output.call_args_list))

    def test_prerequisite_not_completed(self):
        with patch.object(agent, "api", return_value=dict(state="closed", state_reason="not_planned")):
            self.assertFalse(agent.unblocked(self.item))

    def test_hardware_cannot_be_claimed(self):
        self.item["labels"].append(dict(name="hardware"))
        with self.assertRaises(SystemExit):
            agent.eligible(self.item)

    def test_existing_branch_prevents_assignment(self):
        with patch.object(agent, "api", side_effect=[
            self.item, dict(state="closed", state_reason="completed"),
            {"object": {"sha": "abc"}}, agent.subprocess.CalledProcessError(1, "gh")
        ]) as api, self.assertRaises(SystemExit):
            agent.claim(4, "dot")
        self.assertEqual(api.call_count, 4)

    def test_session_and_stale(self):
        self.item.update(assignees=[dict(login="yoooche")],
                         labels=[dict(name="agent:dot"), dict(name="state:claimed")])
        self.item["body"] += "\nOwner: " + self.owner
        agent.validate_owner(self.item, self.owner)
        with self.assertRaises(SystemExit):
            agent.validate_owner(self.item, self.owner[:-1] + "2")
        self.item["labels"].append(dict(name="stale"))
        with self.assertRaises(SystemExit):
            agent.validate_owner(self.item, self.owner)

    def test_queue_releases_only_cloud_and_never_reassigns_stale(self):
        def task(n, *tags):
            return dict(self.item, number=n, updated_at="2020-01-01T00:00:00Z",
                        labels=[dict(name=t) for t in tags])
        items = [task(4, "cloud", "state:backlog"), task(12, "hardware", "state:backlog"),
                 task(5, "cloud", "state:claimed")]
        with patch.object(agent, "api", side_effect=[items, dict(state="closed",
                          state_reason="completed"), {}, {}]) as api:
            agent.maintain()
        self.assertEqual(api.call_count, 4)
        self.assertIn(f"milestone={agent.MILESTONE}&", api.call_args_list[0].args[0])
        self.assertEqual(api.call_args_list[2].args, ("issues/4/labels",
                         {"labels": ["cloud", "state:ready"]}, "PUT"))
        self.assertEqual(api.call_args_list[3].args, ("issues/5/labels", {"labels": ["stale"]}))
