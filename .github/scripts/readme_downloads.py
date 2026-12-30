"""Refresh the README's release dates and standalone download buttons."""
import argparse
import base64
import json
import os
import re
import time
from datetime import datetime, timezone
from urllib.request import Request, urlopen

REPO = "madebyjordan/halo-3-reloaded"
LAUNCHER = "madebyjordan/halo-reloaded-launcher"
BASE = f"https://github.com/{REPO}/releases"
LAUNCHER_START = "<!-- launcher-release:start -->"
LAUNCHER_END = "<!-- launcher-release:end -->"
START = "<!-- standalone-downloads:start -->"
END = "<!-- standalone-downloads:end -->"
VERSION = r"v?([0-9]+)\.([0-9]+)\.([0-9]+)"
# Order matches the buttons in the README. Only uploaded packages get a link.
PACKAGES = (
    ("Halo3-Setup.exe", "windows-setup", "Windows · Installer"),
    ("Halo3-Windows-Portable.zip", "windows-zip", "Windows · Portable ZIP"),
    ("Halo3-x86_64.AppImage", "linux-appimage", "Linux · AppImage"),
    ("Halo3-{tag}-Linux-x86_64.tar.gz", "linux-tar", "Linux · tar.gz"),
    ("Halo3-x86_64.flatpak", "linux-flatpak", "Linux · Flatpak"),
    ("Halo3-macos-arm64.dmg", "macos-arm64", "macOS · Apple silicon"),
    ("Halo3-macos-x86_64.dmg", "macos-intel", "macOS · Intel"),
    ("Halo3-Reloaded-Android-arm64.apk", "android-arm64", "Android · ARM64 APK"),
)


def packages(release):
    uploaded = {a["name"] for a in release["assets"]
                if a["state"] == "uploaded" and a["size"] > 0}
    for filename, image, label in PACKAGES:
        name = filename.format(tag=release["tag_name"])
        if name in uploaded:
            yield name, image, label


def download_rows(releases):
    # The API can list backfilled tags out of order. Match the launcher's numeric ordering.
    selected = {}
    for release in releases:
        if release["draft"] or not release.get("published_at"):
            continue
        beta = release["prerelease"]
        match = re.fullmatch(VERSION + (r"-beta\.([0-9]+)" if beta else ""), release["tag_name"])
        if not match or not any(packages(release)):
            continue
        channel = "Beta" if beta else "Stable"
        version = tuple(map(int, match.groups()))
        if channel not in selected or version > selected[channel][0]:
            selected[channel] = (version, release)
    if set(selected) != {"Stable", "Beta"}:
        raise ValueError("Incomplete release list. Keeping the existing downloads.")
    stable, beta = selected["Stable"][1], selected["Beta"][1]
    stable_at, beta_at = published(stable), published(beta)
    same_day = stable_at.date() == beta_at.date()
    return [row("Stable", stable, stable_at > beta_at, same_day),
            row("Beta", beta, beta_at > stable_at, same_day)]


def published(release):
    stamp = release["published_at"]
    if not isinstance(stamp, str):
        raise ValueError("Missing publication date")
    return datetime.fromisoformat(stamp.replace("Z", "+00:00")).astimezone(timezone.utc)


def release_info(channel, release, newest=False, show_time=False):
    repo = LAUNCHER if channel == "Launcher" else REPO
    title = "Halo Reloaded launcher" if channel == "Launcher" else f"Standalone · {channel}"
    tag = release["tag_name"]
    when = published(release)
    date = f"{when.day} {when:%b %Y}"
    if show_time:
        date += f" at {when:%H:%M} UTC"
    label = " &nbsp;·&nbsp; <strong>Newest</strong>" if newest else ""
    return (f'<h3 align="center">{title}</h3>\n\n<p align="center">\n'
            f'  <strong><a href="https://github.com/{repo}/releases/tag/{tag}">'
            f'{tag}</a></strong> &nbsp;·&nbsp; {date}{label}\n</p>')


def launcher_info():
    # The launcher ships separately. Its download buttons always follow /latest.
    try:
        release = api("releases/latest", repo=LAUNCHER)
        if release["draft"] or release["prerelease"] or not re.fullmatch(VERSION, release["tag_name"]):
            raise ValueError("Unexpected launcher release")
        return release_info("Launcher", release)
    except (OSError, KeyError, TypeError, ValueError) as error:
        print(f"Keeping existing launcher details: {error}")
        return None


def row(channel, release, newest, show_time):
    tag = release["tag_name"]
    buttons = "\n".join(
        f'  <a href="{BASE}/download/{tag}/{name}"><img src="docs/readme/{image}.svg" '
        f'alt="Download {tag} for {label}"></a>'
        for name, image, label in packages(release)
    )
    return (f'{release_info(channel, release, newest, show_time)}\n\n'
            f'<p align="center">\n{buttons}\n</p>')


def update(text, rows, launcher=None):
    # Reject overlapping sections even when only the game rows need updating.
    markers = (LAUNCHER_START, LAUNCHER_END, START, END)
    if any(text.count(marker) != 1 for marker in markers):
        raise ValueError("Expected exactly one of each download marker")
    launcher_start, launcher_end, start, end = map(text.index, markers)
    if not launcher_start < launcher_end < start < end:
        raise ValueError("Download markers out of order")
    text = text[:start] + "\n\n".join([START, *rows, END]) + text[end + len(END):]
    if launcher is not None:
        text = (text[:launcher_start] + "\n\n".join([LAUNCHER_START, launcher, LAUNCHER_END])
                + text[launcher_end + len(LAUNCHER_END):])
    return text


def api(path, method="GET", payload=None, *, repo=REPO):
    headers = {"Accept": "application/vnd.github+json", "User-Agent": "halo-3-reloaded-readme",
               "X-GitHub-Api-Version": "2026-03-10"}
    if token := os.getenv("GITHUB_TOKEN"):
        headers["Authorization"] = f"Bearer {token}"
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode()
    request = Request(f"https://api.github.com/repos/{repo}/{path}", data=data,
                      headers=headers, method=method)
    with urlopen(request, timeout=30) as response:
        return None if response.status == 204 else json.load(response)


def releases():
    page = 1
    while True:
        batch = api(f"releases?per_page=100&page={page}")
        yield from batch
        if len(batch) < 100:
            return
        page += 1


def update_master(change):
    # Master requires passing CI. Dispatch it explicitly because a push made by
    # the workflow token doesn't trigger another push workflow.
    branch = f"check/readme-{os.environ['GITHUB_RUN_ID']}-{os.environ['GITHUB_RUN_ATTEMPT']}"
    base = api("git/ref/heads/master")["object"]["sha"]
    api("git/refs", "POST", {"ref": f"refs/heads/{branch}", "sha": base})
    try:
        commit = api("contents/README.md", "PUT", {**change, "branch": branch})["commit"]
        if [parent["sha"] for parent in commit["parents"]] != [base]:
            raise RuntimeError("Unexpected parent for the README commit")
        run = api("actions/workflows/ci.yml/dispatches", "POST", {"ref": branch})
        print(f"Waiting for {run['html_url']}", flush=True)
        deadline = time.monotonic() + 30 * 60
        while time.monotonic() < deadline:
            status = api(f"actions/runs/{run['workflow_run_id']}")
            if status["head_sha"] != commit["sha"]:
                raise RuntimeError("CI ran on a different commit")
            if status["status"] == "completed":
                if status["conclusion"] != "success":
                    raise RuntimeError(f"README checks ended with {status['conclusion']}")
                # Branch protection doesn't count checks from dispatched runs, so
                # report each job that passed as a commit status.
                for job in api(f"actions/runs/{run['workflow_run_id']}/jobs")["jobs"]:
                    if job["conclusion"] == "success":
                        api(f"statuses/{commit['sha']}", "POST", {
                            "state": "success", "context": job["name"], "target_url": job["html_url"]})
                # If master advanced, let the next refresh start from its new tip.
                api("git/refs/heads/master", "PATCH", {"sha": commit["sha"], "force": False})
                return
            time.sleep(20)
        raise TimeoutError("Timed out waiting for README checks")
    finally:
        api(f"git/refs/heads/{branch}", "DELETE")


def refresh(rows, launcher=None):
    # Validate both files before writing. Each branch retains its own text and history.
    changes = []
    for branch in ("master", "beta"):
        current = api(f"contents/README.md?ref={branch}")
        text = base64.b64decode(current["content"]).decode()
        updated = update(text, rows, launcher)
        if updated != text:
            changes.append({
                "branch": branch,
                "message": "Refresh release dates and download buttons",
                "content": base64.b64encode(updated.encode()).decode(),
                "sha": current["sha"],  # Reject a concurrent edit instead of overwriting it.
            })
        else:
            print(f"{branch} downloads are current.")
    for change in changes:
        if change["branch"] == "master":
            update_master(change)
        else:
            api("contents/README.md", "PUT", change)
        print(f"Updated {change['branch']} downloads.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apply", action="store_true", help="Commit changed download rows to GitHub")
    args = parser.parse_args()
    if args.apply and (not os.getenv("GITHUB_TOKEN") or os.getenv("GITHUB_REPOSITORY") != REPO):
        parser.error("--apply is reserved for the repository workflow")
    rows = download_rows(releases())
    launcher = launcher_info()
    if args.apply:
        refresh(rows, launcher)
    else:
        print("\n\n".join(([launcher] if launcher else []) + rows))
