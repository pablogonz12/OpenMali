#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""`farm ready`: READY-TO-MERGE table for all open PRs (head, covering smoke job, GitHub checks, review threads, symlinks, mergeable).
Pure decision functions (no network) are unit-tested in test_farm.py; fetch_* shell out to gh/git."""
import json, os, re, subprocess, time

REPO_DEFAULT = "pablogonz12/mali-open"
OPENMALI_REPOS = {REPO_DEFAULT, "pablogonz12/openmali"}
PR_CI_PATH = ".github/workflows/ci.yml"
PR_CI_JOBS = ("lint", "check")
BAD_PATHS = ("third_party", "vk/deqp/lists", "vk/deqp/out")


def draw_skip_mask(job):
    """The operator's subset mask, not a feature-gated skip reported by a test."""
    env = job.get("env") or ""
    if isinstance(env, dict):
        return bool(str(env.get("MALI_SKIP_CASES") or "").strip(","))
    selected = ""
    if isinstance(env, str):
        for token in env.split():
            key, sep, value = token.partition("=")
            if sep and key == "MALI_SKIP_CASES":
                selected = value  # the runners use the last assignment, including an explicit empty one
    return bool(selected.strip(","))


def covering_job(jobs, head, is_anc, suite="smoke"):
    """newest job of SUITE whose tested commit contains HEAD (head itself, or a --merge-with-main commit with head as parent).
    -> (job|None, stale_job|None, unknown_job|None): stale = newest job whose commit is an ANCESTOR of head (an older head was tested, the current one was not).
    Jobs submitted with --only or a non-empty draw skip mask run a subset and never count as the full smoke gate.
    is_anc returns True/False, or None when git could not tell (e.g. a pruned --merge-with-main commit): such a job is
    reported as unknown, never as "not an ancestor"."""
    cover = stale = unknown = None
    for j in reversed(jobs):
        if j.get("suite") != suite or j.get("dirty") or j.get("only") or not j.get("commit"):
            continue
        if suite == "smoke" and draw_skip_mask(j):
            continue
        c = j["commit"]
        a = c == head or is_anc(head, c)
        b = None if a else is_anc(c, head)
        if a is None or (not a and b is None):
            unknown = unknown or j
            continue
        if cover is None and a:
            cover = j
        elif stale is None and b:
            stale = j
        if cover:
            break
    return cover, stale, unknown


def job_state(j, verdict_fn):
    v = verdict_fn(j)
    if v == "pass" and any(p.get("state") == "cancelled" for p in j.get("parts", {}).values()):
        return "partial"   # a requested part was cancelled: the other parts passing is not the full gate
    return {"pass": "pass", "pending": "pending", "cancelled": "none"}.get(v, "FAIL")


def checks_state(rollup):
    """gh statusCheckRollup -> ok | pending | FAIL | none"""
    if not rollup:
        return "none"
    bad = pend = False
    for c in rollup:
        status = (c.get("status") or "").upper()
        concl = (c.get("conclusion") or c.get("state") or "").upper()
        if status and status != "COMPLETED" or concl in ("PENDING", "EXPECTED", ""):
            pend = True
        elif concl not in ("SUCCESS", "NEUTRAL", "SKIPPED"):
            bad = True
    return "FAIL" if bad else "pending" if pend else "ok"


def newest_pr_ci(pr, runs):
    """Newest actual OpenMali CI run of this PR, not green checks for a former head or different trigger."""
    head, number, base = pr.get("headRefOid"), pr.get("number"), pr.get("baseRefName")
    if base != "main" or type(number) is not int or not isinstance(head, str) or not re.fullmatch(r"[a-f0-9]{40}", head):
        return None
    matches = [
        r for r in runs
        if r.get("path") == PR_CI_PATH and r.get("event") == "pull_request" and r.get("head_sha") == head
        and type(r.get("id")) is int and r["id"] > 0
        and any(p.get("number") == number and (p.get("base") or {}).get("ref") == base
                and (p.get("head") or {}).get("sha") == head for p in (r.get("pull_requests") or ()))
    ]
    return max(matches, key=lambda r: r["id"], default=None)


def required_ci_state(pr, runs, jobs):
    """Pure decision; earlier successful jobs within the SAME run can survive a failed-jobs-only rerun."""
    run = newest_pr_ci(pr, runs)
    if run is None:
        return "missing"
    if run.get("status") != "completed":
        return "pending"
    if run.get("conclusion") != "success":
        return "FAIL"
    attempt = run.get("run_attempt")
    if type(attempt) is not int or attempt < 1:
        return "missing"
    by_name = {name: [] for name in PR_CI_JOBS}
    for job in jobs:
        name = job.get("name")
        if name not in PR_CI_JOBS:
            continue
        seq = job.get("run_attempt")
        if (job.get("run_id") != run["id"] or job.get("head_sha") != pr["headRefOid"]
                or type(seq) is not int or not 1 <= seq <= attempt):
            return "missing"
        by_name[name].append(job)
    if any(not rows for rows in by_name.values()):
        return "missing"
    for rows in by_name.values():
        latest = max(j["run_attempt"] for j in rows)
        current = [j for j in rows if j["run_attempt"] == latest]
        if len(current) != 1:
            return "missing"
        if current[0].get("status") != "completed":
            return "pending"
        if current[0].get("conclusion") != "success":
            return "FAIL"
    return "ok"


def bad_files(paths):
    """symlinks are checked by the caller (mode 120000); here: files that must never be in a PR"""
    return [p for p in paths if any(p == b or p.startswith(b + "/") for b in BAD_PATHS)]


def verdict(row):
    """READY only when every column is green; otherwise the first blocker"""
    if row["smoke"] == "none":
        return "no smoke for head"
    if row["smoke"] == "partial":
        return "smoke job has cancelled part(s)"
    if row["smoke"] == "unknown":
        return "smoke ancestry unknown (commit not resolvable)"
    if row["smoke"] == "stale":
        return "smoke is for an older head"
    if row["smoke"] == "pending":
        return "smoke pending"
    if row["smoke"] == "FAIL":
        return "smoke FAIL"
    if row["checks"] == "missing":
        return row.get("ci_reason") or "no verified GitHub CI for head"
    if row["checks"] in ("FAIL", "pending"):
        reason = row.get("ci_reason")
        return f"GitHub checks {row['checks']}" + (f": {reason}" if reason else "")
    if row["threads"]:
        return f"{row['threads']} unresolved thread(s)"
    if row["links"]:
        return "symlink/forbidden files: " + ",".join(row["links"][:3])
    if row["mergeable"] != "MERGEABLE":
        return f"not mergeable ({row['mergeable']})"
    if row["draft"]:
        return "draft"
    return "READY"


def make_row(pr, jobs, is_anc, verdict_fn, threads, links, exact_ci="missing"):
    head = pr["headRefOid"]
    cover, stale, unknown = covering_job(jobs, head, is_anc)
    smoke = job_state(cover, verdict_fn) if cover else ("unknown" if unknown else "stale" if stale else "none")
    if not cover and unknown and not stale:
        stale = unknown
    checks = checks_state(pr.get("statusCheckRollup"))
    if checks not in ("FAIL", "pending") and exact_ci is not None:
        checks = exact_ci
    row = {"pr": pr["number"], "head": head[:8], "title": (pr.get("title") or "")[:40], "draft": bool(pr.get("isDraft")),
           "smoke": smoke, "job": (cover or stale or {}).get("id", "-")[9:] if (cover or stale) else "-",
           "checks": checks, "threads": threads, "links": links,
           "mergeable": pr.get("mergeable") or "UNKNOWN"}
    row["verdict"] = verdict(row)
    return row


def render(rows):
    h = f"{'PR':>5} {'head':8} {'smoke':8} {'job':14} {'checks':8} {'thr':>3} {'merge':11} verdict"
    out = [h]
    for r in sorted(rows, key=lambda r: (r["verdict"] != "READY", r["pr"])):
        out.append(f"{r['pr']:>5} {r['head']:8} {r['smoke']:8} {r['job'][:14]:14} {r['checks']:8} {r['threads']:>3} {r['mergeable'][:11]:11} {r['verdict']}")
    out.append(f"{sum(r['verdict'] == 'READY' for r in rows)} READY of {len(rows)} open PRs")
    return "\n".join(out)


def gh(*a, timeout=None):
    r = subprocess.run(["gh", *a], capture_output=True, text=True, timeout=timeout)
    if r.returncode:
        raise SystemExit("farm: gh " + " ".join(a[:3]) + ": " + r.stderr.strip()[:200])
    return r.stdout


def fetch_prs(repo):
    return json.loads(gh("pr", "list", "-R", repo, "--state", "open", "--limit", "200", "--json",
                         "number,title,headRefOid,baseRefName,isDraft,mergeable,statusCheckRollup"))


def fetch_exact_ci(repo, pr):
    """Return (state, reason); one refresh retry for a moving run, bounded read-only requests."""
    head, number = pr.get("headRefOid"), pr.get("number")
    if pr.get("baseRefName") != "main" or type(number) is not int or not isinstance(head, str) or not re.fullmatch(r"[a-f0-9]{40}", head):
        return "missing", "no compatible GitHub CI policy for this PR target/head"
    deadline = time.monotonic() + 25

    def request(*args):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("GitHub CI request budget expired")
        return json.loads(gh(*args, timeout=min(10, remaining)))

    def read_pages(path, key):
        return [r for page in request("api", "--paginate", "--slurp", path) for r in page[key]]

    endpoint = f"repos/{repo}/actions/workflows/ci.yml/runs?event=pull_request&head_sha={head}&per_page=100"
    try:
        for _ in range(2):
            runs = read_pages(endpoint, "workflow_runs")
            run = newest_pr_ci(pr, runs)
            if run is None:
                return "missing", "no verified GitHub CI run for this PR head"
            rid = run["id"]
            if run.get("status") != "completed":
                return "pending", f"CI run {rid} has not finished"
            if run.get("conclusion") != "success":
                return "FAIL", f"CI run {rid} did not succeed"
            jobs = read_pages(f"repos/{repo}/actions/runs/{rid}/jobs?filter=all&per_page=100", "jobs")
            state = required_ci_state(pr, runs, jobs)
            if state != "ok":
                return state, f"CI run {rid} lacks successful, verified lint and check results"
            current = request("pr", "view", str(number), "-R", repo, "--json", "number,state,headRefOid,baseRefName")
            if current != {"number": number, "state": "OPEN", "headRefOid": head, "baseRefName": "main"}:
                return "missing", "PR changed while verifying GitHub CI"
            fresh = newest_pr_ci(current, read_pages(endpoint, "workflow_runs"))
            fields = ("id", "run_attempt", "status", "conclusion")
            if fresh is not None and all(fresh.get(k) == run.get(k) for k in fields):
                return "ok", ""
        return "missing", "GitHub CI changed during verification; check again"
    except (AttributeError, KeyError, OSError, subprocess.TimeoutExpired, SystemExit, TypeError, ValueError):
        return "missing", "GitHub CI evidence unavailable; check again"

def fetch_threads(repo, n):
    """unresolved review threads; follows the GraphQL cursor so thread 101+ is counted"""
    owner, name = repo.split("/")
    q = ('query($o:String!,$n:String!,$p:Int!,$c:String){repository(owner:$o,name:$n){pullRequest(number:$p){'
         'reviewThreads(first:100,after:$c){pageInfo{hasNextPage endCursor} nodes{isResolved isOutdated}}}}}')
    total, cursor = 0, None
    while True:
        args = ["api", "graphql", "-f", f"query={q}", "-f", f"o={owner}", "-f", f"n={name}", "-F", f"p={n}"]
        if cursor:
            args += ["-F", f"c={cursor}"]
        rt = json.loads(gh(*args))["data"]["repository"]["pullRequest"]["reviewThreads"]
        total += sum(1 for t in rt["nodes"] if not t["isResolved"])
        if not rt["pageInfo"]["hasNextPage"]:
            return total
        cursor = rt["pageInfo"]["endCursor"]


def symlink_paths(entries_by_dir, files):
    """pure: files whose tree entry at head has mode 120000. entries_by_dir: dir -> {name: mode}"""
    out = []
    for f in files:
        d, _, base = f.rpartition("/")
        if entries_by_dir.get(d, {}).get(base) == "120000":
            out.append(f)
    return out


def fetch_links(repo, n, head):
    """changed files that are forbidden paths or symlinks: every file page is read (--paginate) and every non-removed file's entry in the git tree
    at head is checked for mode 120000 (the contents API follows links to files, and patch size says nothing about the file type).
    Any gh failure aborts (gh() exits) so a partial inspection never yields READY."""
    d = [f for page in json.loads(gh("api", "--paginate", "--slurp", f"repos/{repo}/pulls/{n}/files?per_page=100")) for f in page]
    bad = bad_files([f["filename"] for f in d])
    live = [f["filename"] for f in d if f.get("status") != "removed" and f["filename"] not in bad]
    trees = {}
    for dr in sorted({f.rpartition("/")[0] for f in live}):
        t = json.loads(gh("api", f"repos/{repo}/git/trees/{head}" + (f":{dr}" if dr else "")))
        trees[dr] = {e["path"]: e["mode"] for e in t.get("tree", [])}
    return bad + symlink_paths(trees, live)


def run(repo, jobs, is_anc, verdict_fn, only=None):
    rows = []
    for pr in fetch_prs(repo):
        if only and pr["number"] not in only:
            continue
        row = make_row(pr, jobs, is_anc, verdict_fn, fetch_threads(repo, pr["number"]),
                       fetch_links(repo, pr["number"], pr["headRefOid"]), exact_ci=None)
        # Query Actions for possible READY rows only. Other --repo targets keep their existing displayed policy.
        if repo.lower() in OPENMALI_REPOS and row["verdict"] == "READY":
            row["checks"], row["ci_reason"] = fetch_exact_ci(repo, pr)
            row["verdict"] = verdict(row)
        rows.append(row)
    return rows
