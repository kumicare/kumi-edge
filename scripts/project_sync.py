"""Reconcile the private Phase 0 Project from GitHub metadata only."""
import json
import subprocess

PROJECT = "PVT_kwDOFAv9mc4Bwts3"
ROLES = {"dot": "Dot", "codex": "Codex", "claude": "Claude Code", "grok": "Grok Bot",
         "gemini": "Gemini"}
QUERY = """
query {
  organization(login:"kumicare") {
    projectV2(number:1) {
      id public
      fields(first:40) { nodes {
        ... on ProjectV2FieldCommon {id name}
        ... on ProjectV2SingleSelectField {options{id name}}
      }}
      items(first:100) { totalCount nodes {
        id content { ... on Issue {id} }
        fieldValues(first:25) { nodes {
          ... on ProjectV2ItemFieldTextValue {text field {... on ProjectV2FieldCommon {name}}}
          ... on ProjectV2ItemFieldSingleSelectValue {name field {... on ProjectV2FieldCommon {name}}}
        }}
      }}
    }
  }
  repository(owner:"kumicare", name:"kumi-edge") {
    milestone(number:1) { issues(first:100) {totalCount nodes {
      id number state stateReason labels(first:40){nodes{name}}
    }} }
    pullRequests(first:50, states:OPEN) {totalCount nodes {
      number headRefName isCrossRepository isDraft mergeStateStatus
      labels(first:40){nodes{name}}
      commits(last:1){nodes{commit{status{contexts{context state description}}}}}
    }}
  }
}
"""


def graphql(query):
    result = subprocess.check_output(["gh", "api", "graphql", "--input", "-"],
                                     input=json.dumps({"query": query}).encode())
    response = json.loads(result)
    if response.get("errors"):
        raise RuntimeError("Incomplete GitHub response")
    return response["data"]


def rows(connection):
    if connection["totalCount"] != len(connection["nodes"]):
        raise ValueError("Phase 0 query limit exceeded")
    return connection["nodes"]


def labels(item):
    return {x["name"] for x in item["labels"]["nodes"]}


def role(tags, prefix):
    return next((v for k, v in ROLES.items() if prefix + k in tags), "—")


def stage(issue, pr):
    tags = labels(issue)
    if issue["state"] == "CLOSED":
        if issue["stateReason"] == "NOT_PLANNED":
            return "待確認", "已取消"
        return "已完成", "Issue 已完成"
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
    status = pr["commits"]["nodes"][0]["commit"]["status"] or {}
    gate = next((c for c in status.get("contexts", []) if c["context"] == "kumi/cross-review"), {})
    merge = pr["mergeStateStatus"]
    if merge in {"DIRTY", "BEHIND"}:
        return "待修正", "解決衝突" if merge == "DIRTY" else "更新 main"
    if gate.get("state") in {"FAILURE", "ERROR"}:
        if gate.get("description") == "Maintainer-only path changed":
            return "待確認", "需人工確認敏感變更與複審"
        return "待修正", "檢查 Review 意見"
    if merge == "UNSTABLE":
        return "待修正", "檢查 CI"
    if gate.get("state") == "SUCCESS":
        if merge == "CLEAN":
            return "可合併", "等待人工合併"
        return "待審查", "Review 通過，確認 CI 或合併條件"
    return "待審查", "等待最新版本 Review"


def mutate(commands):
    result = []
    for i in range(0, len(commands), 15):
        batch = commands[i:i+15]
        data = graphql("mutation{" + " ".join(f"x{j}:{cmd}" for j, cmd in enumerate(batch)) + "}")
        result.extend(data[f"x{j}"] for j in range(len(batch)))
    return result


def sync():
    data = graphql(QUERY)
    board = data["organization"]["projectV2"]
    if board["id"] != PROJECT or board["public"]:
        raise ValueError("Expected private Kumi dashboard")
    fields = {x["name"]: x for x in board["fields"]["nodes"]}
    options = {o["name"]: o["id"] for o in fields["Status"]["options"]}
    items = {(x["content"] or {}).get("id"): x for x in rows(board["items"])}
    repo = data["repository"]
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
        state, note = stage(issue, pr)
        desired = {"Status": state, "開發 Agent": role(labels(issue), "agent:"),
                   "審查 Agent": role(labels(pr), "review:") if pr else "—",
                   "進度摘要": f'PR #{pr["number"]} · {note}' if pr else note}
        old = {v["field"]["name"]: v.get("name", v.get("text"))
               for v in item.get("fieldValues", {}).get("nodes", []) if v.get("field")}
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
    sync()
