"""Exclusive reviewer sessions and SHA-specific GitHub commit statuses."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import uuid

from agent import AGENTS, LOGIN, REPO, api, field, labels, require, validate_owner

CONTEXT = "kumi/cross-review"
MARKER = "Kumi peer review v1"
ASSIGNED = {14: "codex", 15: "grok", 16: "claude", 17: "codex", 18: "claude", 20: "claude"}
STATES = {"PASS": ("success", "passed"), "CHANGES_REQUESTED": ("failure", "changes-requested"),
          "PENDING": ("pending", "pending")}


def context(n):
    pr = api(f"pulls/{n}")
    require(pr["state"] == "open" and (pr["head"]["repo"] or {}).get("full_name") == REPO,
            "Expected open same-repo PR")
    branch = re.fullmatch(r"agent/(\d+)", pr["head"]["ref"])
    require(branch, "No claimed issue")
    issue = api("issues/" + branch[1])
    owner = field(pr["body"], "Owner")
    validate_owner(issue, owner)
    return pr, owner.split("-")[0]


def allowed(n, author, agent):
    return agent in AGENTS and agent != author and ASSIGNED.get(n, agent) == agent


def lock_path(n, sha):
    return f"heads/review-lock/{n}/{sha}"


def reservation(n, sha):
    path = lock_path(n, sha)
    refs = api("git/matching-refs/" + path)
    for ref in refs:
        if ref["ref"] == "refs/" + path:
            commit = api("git/commits/" + ref["object"]["sha"])
            require([p["sha"] for p in commit["parents"]] == [sha], "Invalid review lock")
            msg = commit["message"]
            require(re.fullmatch(r"review #\d+ [a-z]+-[0-9a-f-]{36}", msg)
                    and msg.startswith(f"review #{n} "), "Malformed lock")
            return msg.split()[-1]
    return None


def claim(n, agent):
    pr, author = context(n)
    require(allowed(n, author, agent), "Self-review or different assigned reviewer")
    sha = pr["head"]["sha"]
    session = f"{agent}-{uuid.uuid4()}"
    # A branch creation must never install workflows from the reviewed tree.
    require(pr["base"]["ref"] == "main" and pr["base"]["repo"]["full_name"] == REPO,
            "Expected trusted main base")
    tree = api("git/commits/" + pr["base"]["sha"])["tree"]["sha"]
    commit = api("git/commits", dict(message=f"review #{n} {session}", tree=tree, parents=[sha]))
    try:
        api("git/refs", dict(ref="refs/" + lock_path(n, sha), sha=commit["sha"]))
    except subprocess.CalledProcessError:
        raise SystemExit("Lock unavailable. Do not start or reuse another session.") from None
    print("Reserved:", session, sha, flush=True)
    require(reservation(n, sha) == session and context(n)[0]["head"]["sha"] == sha,
            "Head changed. Reclaim current version.")
    sync(n)


def verdict(comments, session, sha):
    result = "PENDING"
    if not session:
        return result
    prefix = f"{MARKER}\nReviewer: {session}\nReviewed-Commit: {sha}\nResult: "
    for comment in comments:
        body = (comment["body"] or "").replace("\r", "")
        if comment["user"]["login"] != LOGIN or not body.startswith(prefix):
            continue
        status, _, evidence = body[len(prefix):].partition("\n")
        if status in ("PASS", "CHANGES_REQUESTED") and evidence.strip():
            result = status
    return result


def maintainer_gate(n, pr):
    files = api(f"pulls/{n}/files?per_page=100")
    if len(files) != pr["changed_files"]:
        return "Incomplete file list"
    paths = {f[key] for f in files for key in ("filename", "previous_filename") if key in f}
    protected = any(path.startswith(".github/") or
                    path in {"scripts/review.py", "scripts/agent.py"} for path in paths)
    if protected and "human:" + pr["head"]["sha"] not in labels(pr):
        return "Maintainer-only path changed"
    return None


def sync(n):
    pr, author = context(n)
    sha = pr["head"]["sha"]
    session = reservation(n, sha)
    agent = session.split("-")[0] if session else ASSIGNED.get(n)
    require(not agent or allowed(n, author, agent), "Invalid reviewer")
    comments = []
    if session:
        page = 1
        while True:
            batch = api(f"issues/{n}/comments?per_page=100&page={page}")
            comments.extend(batch)
            if len(batch) < 100:
                break
            page += 1
    state, tag = STATES[verdict(comments, session, sha)]
    current = context(n)[0]
    require(current["head"]["sha"] == sha, "Head changed during sync")
    reason = maintainer_gate(n, current)
    if reason:
        state = "failure"
        if tag == "passed":
            tag = "pending"
    api(f"statuses/{sha}", dict(state=state, context=CONTEXT,
        description=reason or f"PR #{n} / {agent or 'unassigned'} / {tag}",
        target_url=pr["html_url"]))
    wanted = {"review:" + tag}
    if agent:
        wanted.add("review:" + agent)
    old = {label for label in labels(pr) if label.startswith("review:")}
    for label in old - wanted:
        api(f"issues/{n}/labels/{label}", method="DELETE")
    if wanted - old:
        api(f"issues/{n}/labels", {"labels": sorted(wanted)})
    print(n, sha, session or "unclaimed", tag)


def submit(n, session, sha, result, report):
    pr, author = context(n)
    require(sha == pr["head"]["sha"] and session == reservation(n, sha)
            and allowed(n, author, session.split("-")[0]), "Wrong reviewer or outdated revision")
    require(report.strip(), "Include tests, findings and remaining risks")
    body = f"{MARKER}\nReviewer: {session}\nReviewed-Commit: {sha}\nResult: {result}\n\n{report}"
    print(api(f"issues/{n}/comments", {"body": body})["html_url"], flush=True)
    sync(n)


def event():
    data = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())
    item = data.get("issue") or data.get("pull_request")
    if "issue" in data and ("pull_request" not in item or
                            data["comment"]["user"]["login"] != LOGIN):
        return
    if item["state"] == "open":
        sync(item["number"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="op", required=True)
    commands.add_parser("event")
    for op in ("claim", "sync", "submit"):
        cmd = commands.add_parser(op)
        cmd.add_argument("number", type=int)
        if op == "claim":
            cmd.add_argument("agent", choices=AGENTS)
        if op == "submit":
            cmd.add_argument("session")
            cmd.add_argument("sha")
            cmd.add_argument("result", choices=("PASS", "CHANGES_REQUESTED"))
            cmd.add_argument("report", type=Path)
    a = parser.parse_args()
    if a.op == "event":
        event()
    elif a.op == "claim":
        claim(a.number, a.agent)
    elif a.op == "sync":
        sync(a.number)
    else:
        submit(a.number, a.session, a.sha, a.result, a.report.read_text())
