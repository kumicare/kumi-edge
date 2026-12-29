"""Reconcile the private GitHub Project of the active milestone from GitHub metadata only."""
import json
import os
from pathlib import Path
import subprocess
import sys

REPO = "kumicare/kumi-edge"
PROJECT = "PVT_kwDOFAv9mc4Bwts3"
# The active milestone. scripts/agent.py reads the same file. No import, because python -I skips scripts/.
MILESTONE = int((Path(__file__).resolve().parent / "milestone.txt").read_text())
ROLES = {"dot": "Dot", "codex": "Codex", "claude": "Claude Code", "grok": "Grok Bot",
         "gemini": "Gemini"}
# Status texts written by scripts/review.py.
INCOMPLETE = "Incomplete file list"
SENSITIVE = "SENSITIVE FILES"
REFUSED = ("GitHub refused the project token. "
           "Check its permission and expiry, see docs/PROJECTS.md. ")
BOARD = """
query {
  organization(login:"kumicare") {
    projectV2(number:1) {
      id public
      fields(first:40) { totalCount nodes {
        ... on ProjectV2FieldCommon {id name}
        ... on ProjectV2SingleSelectField {options{id name}}
      }}
      items(first:100) { totalCount nodes {
        id content { ... on Issue {id} }
        fieldValues(first:25) { totalCount nodes {
          ... on ProjectV2ItemFieldTextValue {text field {... on ProjectV2FieldCommon {name}}}
          ... on ProjectV2ItemFieldSingleSelectValue {name field {... on ProjectV2FieldCommon {name}}}
        }}
      }}
    }
  }
}
"""
# mergeStateStatus is not used: without push access GitHub reports a PR that is behind as UNSTABLE.
WORK = """
query {
  repository(owner:"kumicare", name:"kumi-edge") {
    milestone(number:MILESTONE) { issues(first:100) {totalCount nodes {
      id number state stateReason labels(first:40){totalCount nodes{name}}
    }} }
    pullRequests(first:50, states:OPEN) {totalCount nodes {
      number headRefName isCrossRepository isDraft mergeable headRefOid
      labels(first:40){totalCount nodes{name}}
      commits(last:1){nodes{commit{
        status{contexts{context state description}}
        statusCheckRollup{state contexts(first:1){checkRunCount}}
      }}}
    }}
  }
}
""".replace("number:MILESTONE", f"number:{MILESTONE}")


def gh(*args, data=None, project=False):
    """Only project calls get PROJECT_SYNC_TOKEN. Everything else uses the ambient gh login."""
    env = dict(os.environ)
    token = env.pop("PROJECT_SYNC_TOKEN", "")
    if project and token:
        env["GH_TOKEN"] = token
    result = subprocess.run(["gh", "api", *args], env=env, capture_output=True,
                            input=json.dumps(data).encode() if data else None)
    try:
        response = json.loads(result.stdout)
    except ValueError:
        response = None
    body = response if isinstance(response, dict) else {}
    errors = body.get("errors")
    if result.returncode or errors or response is None:
        first = errors[0] if errors and isinstance(errors[0], dict) else body
        path = ".".join(map(str, first.get("path") or []))
        reason = " ".join(f'{first.get("type", "")} {path} {first.get("message", "")}'.split())
        reason = reason or " ".join(result.stderr.decode(errors="replace").split())
        refused = (str(body.get("status")) in {"401", "403"} or
                   first.get("type") in {"FORBIDDEN", "INSUFFICIENT_SCOPES", "NOT_FOUND"})
        raise RuntimeError((REFUSED if project and refused else "") +
                           f"gh exit {result.returncode}: {reason[:200]}")
    return response


def graphql(query, project=False):
    return gh("graphql", "--input", "-", data={"query": query}, project=project)["data"]


def behind(pr):
    """Commits on main that the PR head lacks. A merge needs zero."""
    return gh(f'repos/{REPO}/compare/main...{pr["headRefOid"]}?per_page=1')["behind_by"]


def rows(connection):
    if connection["totalCount"] != len(connection["nodes"]):
        raise ValueError("Query limit exceeded")
    return connection["nodes"]


def labels(item):
    return {x["name"] for x in rows(item["labels"])}


def role(tags, prefix):
    return next((v for k, v in ROLES.items() if prefix + k in tags), "—")


def stage(issue, pr):
    tags = labels(issue)
    if issue["state"] == "CLOSED":
        if issue["stateReason"] == "COMPLETED":
            return "已完成", "Issue 已完成"
        return "待確認", "已取消"
    if tags & {"stale", "state:blocked", "state:handoff"}:
        return "待確認", "需確認阻塞或交接"
    if not pr:
        if tags & {"state:claimed", "state:in-progress"}:
            return "開發中", "已認領"
        if "state:review" in tags:
            return "待確認", "找不到進行中的 PR"
        return "待開發", ("可認領" if "state:ready" in tags else
                       "實機驗收" if "hardware" in tags else
                       "外部依賴" if "external" in tags else "等待前置工作")
    if pr["isDraft"]:
        return "開發中", "草稿"
    # Only use the current commit. Review labels may refer to an older push.
    commit = next((c["commit"] for c in pr["commits"]["nodes"]), {})
    contexts = (commit.get("status") or {}).get("contexts", [])
    gate = next((c for c in contexts if c["context"] == "kumi/cross-review"), {})
    checks = commit.get("statusCheckRollup") or {}
    description = gate.get("description") or ""
    update = ("解決衝突" if pr["mergeable"] == "CONFLICTING" else
              "更新 main" if pr["behind"] else "")
    if gate.get("state") in {"FAILURE", "ERROR"}:
        status, notes = (("待確認", ["檔案清單不完整，需人工確認"]) if description == INCOMPLETE else
                         ("待修正", ["依 Review 意見修正"]))
        if update:
            notes.append(update)
    elif update:
        status, notes = "待修正", [update]
        if gate.get("state") == "SUCCESS":
            notes.append("需重新 Review")
    elif checks.get("state") in {"FAILURE", "ERROR"}:
        status, notes = "待修正", ["檢查 CI"]
    elif gate.get("state") != "SUCCESS":
        status, notes = "待審查", ["等待最新版本 Review"]
    elif (pr["mergeable"] == "MERGEABLE" and checks.get("state") == "SUCCESS"
          and checks["contexts"]["checkRunCount"]):
        status, notes = "可合併", ["等待人工合併"]
    else:
        status, notes = "待審查", ["Review 通過，確認 CI 或合併條件"]
    if SENSITIVE in description:
        notes.append("含敏感檔案，合併前檢查差異")
    return status, "；".join(notes)


def mutate(commands):
    result = []
    for i in range(0, len(commands), 15):
        batch = commands[i:i+15]
        data = graphql("mutation{" + " ".join(f"x{j}:{cmd}" for j, cmd in enumerate(batch)) + "}",
                       project=True)
        result.extend(data[f"x{j}"] for j in range(len(batch)))
    return result


def sync():
    board = graphql(BOARD, project=True)["organization"]["projectV2"]
    if not board:
        raise RuntimeError(REFUSED + "No project returned")
    if board["id"] != PROJECT or board["public"]:
        raise ValueError("Expected private Kumi dashboard")
    fields = {x["name"]: x for x in rows(board["fields"])}
    options = {o["name"]: o["id"] for o in fields["Status"]["options"]}
    items = {(x["content"] or {}).get("id"): x for x in rows(board["items"])}
    repo = graphql(WORK)["repository"]
    issues = [i for i in rows(repo["milestone"]["issues"]) if "workflow-test" not in labels(i)]
    prs = {p["headRefName"]: p for p in rows(repo["pullRequests"]) if not p["isCrossRepository"]}
    missing = [i["id"] for i in issues if i["id"] not in items]
    added = mutate([f'addProjectV2ItemById(input:{{projectId:"{PROJECT}",contentId:"{key}"}}){{item{{id}}}}'
                    for key in missing])
    for key, value in zip(missing, added):
        items[key] = value["item"]
    edits = []
    for issue in issues:
        item = items[issue["id"]]
        pr = prs.get(f'agent/{issue["number"]}')
        if pr and not pr["isDraft"] and issue["state"] == "OPEN":
            pr["behind"] = behind(pr)
        state, note = stage(issue, pr)
        desired = {"Status": state, "開發 Agent": role(labels(issue), "agent:"),
                   "審查 Agent": role(labels(pr), "review:") if pr else "—",
                   "進度摘要": f'PR #{pr["number"]} · {note}' if pr else note}
        old = {v["field"]["name"]: v.get("name", v.get("text"))
               for v in (rows(item["fieldValues"]) if "fieldValues" in item else []) if v.get("field")}
        for name, value in desired.items():
            if old.get(name) == value:
                continue
            field = fields[name]["id"]
            val = f'singleSelectOptionId:"{options[value]}"' if name == "Status" else "text:" + json.dumps(value)
            edits.append(f'updateProjectV2ItemFieldValue(input:{{projectId:"{PROJECT}",'
                         f'itemId:"{item["id"]}",fieldId:"{field}",value:{{{val}}}}}){{clientMutationId}}')
    mutate(edits)
    print(f"{len(issues)} issues, {len(added)} added, {len(edits)} fields updated")


if __name__ == "__main__":
    try:
        sync()
    except (RuntimeError, ValueError, KeyError) as error:
        sys.exit(f"Project sync stopped: {type(error).__name__} {error}")
