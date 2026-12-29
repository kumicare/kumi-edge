# Project dashboard

Open the [board](https://github.com/orgs/kumicare/projects/1/views/1) or [agent table](https://github.com/orgs/kumicare/projects/1/views/2). One row is one issue of the active milestone, excluding workflow-test. The active milestone is the number in [scripts/milestone.txt](../scripts/milestone.txt). [agent.py](../scripts/agent.py) uses the same number for claims and the queue. Change it in one PR when a phase starts. Rows of earlier milestones stay on the board but are no longer updated. Its PR is the open one from this repository's `agent/<issue>` branch. The `agent:` and `review:` labels supply the names.

The sync adds missing rows and updates Status, 開發 Agent, 審查 Agent and 進度摘要. It never deletes, archives or edits issues. Remove obsolete rows by hand. It stops when a result is incomplete (100 issues, 100 project items, 50 open PRs). Keep the project private and keep the field names and options.

| Current PR head | Status |
| --- | --- |
| Draft | 開發中 |
| Changes requested | 待修正 |
| Incomplete file list | 待確認 |
| Conflict or behind main | 待修正, the summary also says whether a new review is needed |
| CI failed | 待修正 |
| No verdict yet, or checks still running | 待審查 |
| Review passed, CI passed, no conflict, up to date | 可合併 |

The first matching row wins. The summary also warns about sensitive files. The board does not see every branch rule, for example unresolved conversations. Check the PR on GitHub before merging.

## Project token

The setup is done. The workflow runs every 15 minutes.

- **Where:** the secret `PROJECT_SYNC_TOKEN` in the kumi-edge environment `phase-zero-project` (Settings > Environments). Only the branch `main` may use that environment. Keep that rule, and do not add a repository or organization secret with this name.
- **Permission:** a fine-grained token with resource owner `kumicare` and the organization permission **Projects, Read and write**. For repository access choose public repositories only, without repository permissions. GitHub does not document that fine-grained tokens can change project fields through GraphQL, so the check below is the proof.
- **Check:** open Actions > Phase 0 project sync > Run workflow on `main`. It works when the Reconcile dashboard step ends with a line like `12 issues, 0 added, 3 fields updated`. Because unchanged fields are skipped, writing is proven only when a run reports an update. "GitHub refused the project token" means a wrong permission, a missing approval or an expired token. The notice "Board not synced" on a green run means the secret is missing.
- **Renew:** in your profile open Settings > Developer settings > Personal access tokens > Fine-grained tokens. Create a token as above with an expiration of 90 days or less. If it shows as pending, a kumicare owner must approve it. Replace the value of the environment secret, run the check, then delete the old token.
- **Revoke:** click Delete next to the token on the same page. A kumicare owner can also use the organization's Settings > Personal access tokens > Active tokens > Revoke. Then delete the environment secret, otherwise every run fails.

GitHub documentation: [tokens](https://docs.github.com/en/authentication/keeping-your-account-and-data-secure/managing-your-personal-access-tokens), [environments](https://docs.github.com/en/actions/how-tos/deploy/configure-and-manage-deployments/manage-environments), [revoking](https://docs.github.com/en/organizations/managing-programmatic-access-to-your-organization/reviewing-and-revoking-personal-access-tokens-in-your-organization). GitHub can delay scheduled runs and disables them after 60 days without repository activity.

## Token exposure

Only the last workflow step gets the project token, and the script uses it only for project calls. It reads issues, PRs and checks with the read-only workflow token. The job runs the script of its own `main` commit. The remaining risk: any change to the script or workflow that is merged to `main` can use the token. Inspect such diffs before merging.

To run it by hand, use a trusted checkout of main and a `gh` login with project access: `python3 -I scripts/project_sync.py`.
