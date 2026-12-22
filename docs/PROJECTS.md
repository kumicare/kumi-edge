# Phase 0 dashboard

Open the [board](https://github.com/orgs/kumicare/projects/1/views/1) or [agent table](https://github.com/orgs/kumicare/projects/1/views/2). One row is one milestone 1 issue, excluding workflow-test. Its PR is the open one from this repository's `agent/<issue>` branch. The `agent:` and `review:` labels supply the names.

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

## One-time setup

The workflow runs every 15 minutes. Without the secret it ends green with the notice "Board not synced".

1. **Protect the environment first.** In the kumi-edge repository open Settings > Environments > `phase-zero-project`. Create it if it is missing. Under Deployment branches choose Selected branches and tags and add only the branch `main`. GitHub creates a missing environment without this rule, so check it even if the environment exists.
2. **Create the token.** An owner of kumicare opens their own Settings > Developer settings > Personal access tokens > Fine-grained tokens > Generate new token.
   - Resource owner: `kumicare`. Expiration: 90 days or less.
   - Repository access: public repositories only. Add no repository permissions.
   - Organization permissions: **Projects, Read and write**. Nothing else.
   - If the token shows as pending, an organization owner must approve it.
3. **Store it.** In the same environment choose Add environment secret, name it `PROJECT_SYNC_TOKEN` and paste the token. Do not use a repository or organization secret. Do not keep another copy.
4. **Check it.** Open Actions > Phase 0 project sync > Run workflow on `main`. The Reconcile dashboard step must run and end with a line like `12 issues, 0 added, 3 fields updated`. A green run with the notice means the secret is still missing.

**Revoke:** open the Fine-grained tokens page again and click Delete next to the token. An organization owner can also use the kumicare Settings > Personal access tokens > Active tokens > Revoke. Then delete the environment secret, or replace it with a new token. An expired or revoked token makes the runs fail until you do this.

GitHub documentation: [tokens](https://docs.github.com/en/authentication/keeping-your-account-and-data-secure/managing-your-personal-access-tokens), [environments](https://docs.github.com/en/actions/how-tos/deploy/configure-and-manage-deployments/manage-environments), [revoking](https://docs.github.com/en/organizations/managing-programmatic-access-to-your-organization/reviewing-and-revoking-personal-access-tokens-in-your-organization). GitHub can delay scheduled runs and disables them after 60 days without repository activity.

## Token exposure

Only the last workflow step gets the project token, and the script uses it only for project calls. It reads issues, PRs and checks with the read-only workflow token. The job runs the script of its own `main` commit. The remaining risk: any change to the script or workflow that is merged to `main` can use the token. Inspect such diffs before merging.

To run it by hand, use a trusted checkout of main and a `gh` login with project access: `python3 -I scripts/project_sync.py`.
