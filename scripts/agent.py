"""GitHub-backed coordination for trusted agents sharing one account."""
import argparse
from datetime import datetime, timedelta, timezone
from fnmatch import fnmatchcase
import json
import os
from pathlib import Path
import re
import subprocess
import uuid

REPO = "kumicare/kumi-edge"
LOGIN = "yoooche"
# The active milestone. scripts/project_sync.py reads the same file.
MILESTONE = int((Path(__file__).resolve().parent / "milestone.txt").read_text())
AGENTS = ("codex", "dot", "claude", "grok", "gemini")


def api(path, data=None, method=None):
    cmd = ["gh", "api", f"repos/{REPO}/{path}"]
    if method:
        cmd.extend(["--method", method])
    if data is not None:
        cmd.extend(["--input", "-"])
    return json.loads(subprocess.check_output(cmd, input=json.dumps(data).encode()
                                             if data is not None else None) or "null")


def require(ok, msg):
    if not ok:
        raise SystemExit(msg)


def labels(item):
    return {x["name"] for x in item["labels"]}


def field(body, name):
    values = re.findall(r"^" + name + r":[ \t]*(.*)$", body or "", re.M)
    require(len(values) == 1, "Expected exactly one " + name)
    return values[0].strip()


def eligible(item):
    tags = labels(item)
    require("pull_request" not in item and item["state"] == "open", "Not an open issue")
    require(not item["assignees"] and "Owner:" not in item["body"], "Already assigned")
    require("cloud" in tags and not tags & {"hardware", "external", "stale"}
            and not any(t.startswith("agent:") for t in tags), "Unavailable")


def update(item, state, agent, owner):
    tags = {t for t in labels(item) if not t.startswith(("agent:", "state:"))}
    tags.update({"state:" + state, "agent:" + agent})
    body = item["body"].split("\nOwner:")[0].rstrip() + "\n\nOwner: " + owner
    return api(f'issues/{item["number"]}', dict(labels=sorted(tags), body=body,
                                             assignees=[LOGIN]), "PATCH")


def validate_owner(item, owner):
    agent = owner.split("-")[0]
    require(agent in AGENTS and re.fullmatch(r"[a-z]+-[0-9a-f-]{36}", owner), "Invalid owner")
    require(field(item["body"], "Owner") == owner and "agent:" + agent in labels(item)
            and {a["login"] for a in item["assignees"]} == {LOGIN}
            and item["state"] == "open" and "stale" not in labels(item)
            and labels(item) & {"state:claimed", "state:in-progress", "state:review"},
            "Inactive or mismatched owner")


def in_milestone(item):
    return (item.get("milestone") or {}).get("number") == MILESTONE


def claimable(item):
    return "state:ready" in labels(item) and in_milestone(item)


def claim(n, agent):
    item = api(f"issues/{n}")
    eligible(item)
    require(claimable(item), f"Not a ready issue of milestone {MILESTONE}")
    require(field(item["body"], "Scope"), "Missing scope")
    require(unblocked(item), "Dependencies incomplete")
    sha = api("git/ref/heads/main")["object"]["sha"]
    owner = f"{agent}-{uuid.uuid4()}"
    # Atomic create, never update. Even two callers reading Ready cannot both win.
    branch = f"agent/{n}"
    try:
        api("git/refs", {"ref": "refs/heads/" + branch, "sha": sha})
    except subprocess.CalledProcessError:
        raise SystemExit("Reservation failed. Stop and inspect the issue and remote branch.") from None
    print("Reserved", branch, owner, flush=True)
    item = api(f"issues/{n}")
    eligible(item)
    require(claimable(item), "State or milestone changed. Ask maintainer to reconcile the reserved branch.")
    item = update(item, "claimed", agent, owner)
    # The update keeps a milestone that somebody changed after the read above.
    require(in_milestone(item), f"Milestone changed. Ask maintainer to reconcile {branch} and the assignment {owner}.")
    validate_owner(item, owner)
    print("Claim confirmed. Use a clean checkout of", branch)


def unblocked(item):
    deps = field(item["body"], "Depends").split()
    for dep in deps:
        require(re.fullmatch(r"#[1-9][0-9]*", dep), "Invalid dependency")
        other = api("issues/" + dep[1:])
        if other["state"] != "closed" or other.get("state_reason") != "completed":
            return False
    return True


def check():
    pr = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())["pull_request"]
    match = re.fullmatch(r"agent/([1-9][0-9]*)", pr["head"]["ref"])
    require(match and pr["head"]["repo"]["full_name"] == REPO, "Use claimed branch")
    n = int(match[1])
    body = (pr["body"] or "").replace("\r", "")
    require(re.findall(r"(?im)^closes #(\d+)\s*$", body) == [str(n)], "Link the claimed issue")
    item = api(f"issues/{n}")
    validate_owner(item, field(body, "Owner"))
    scopes = field(item["body"], "Scope").split()
    files = api(f'pulls/{pr["number"]}/files?per_page=100')
    require(len(files) == pr["changed_files"], "Split large PR or request human review")
    for file in files:
        for name in {file["filename"], file.get("previous_filename", file["filename"])}:
            require(any(fnmatchcase(name, pattern) for pattern in scopes), "Outside scope: " + name)


def maintain():
    cutoff = datetime.now(timezone.utc) - timedelta(hours=4)
    for item in api(f"issues?milestone={MILESTONE}&state=all&per_page=100"):
        tags = labels(item)
        if "pull_request" in item or "workflow-test" in tags:
            continue
        path = f'issues/{item["number"]}/labels'
        if item["state"] == "closed":
            if item.get("state_reason") == "completed" and "state:done" not in tags:
                done = {t for t in tags if not t.startswith("state:") and t != "stale"}
                api(path, {"labels": sorted(done | {"state:done"})}, "PUT")
            continue
        if "state:backlog" in tags and "cloud" in tags and unblocked(item):
            eligible(item)
            api(path, {"labels": sorted((tags - {"state:backlog"}) | {"state:ready"})}, "PUT")
        elif tags & {"state:claimed", "state:in-progress"} and "stale" not in tags:
            if datetime.fromisoformat(item["updated_at"].replace("Z", "+00:00")) < cutoff:
                api(path, {"labels": ["stale"]})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    take = sub.add_parser("claim")
    take.add_argument("issue", type=int)
    take.add_argument("agent", choices=AGENTS)
    sub.add_parser("check")
    sub.add_parser("maintain")
    args = parser.parse_args()
    if args.action == "claim":
        claim(args.issue, args.agent)
    elif args.action == "check":
        check()
    else:
        maintain()
