"""Offline checks for release selection and the two independent README updates."""
import base64
import os
import unittest
from unittest.mock import call, patch

import readme_downloads as downloads


def release(tag, *files, beta=False, draft=False):
    return {
        "tag_name": tag, "draft": draft, "prerelease": beta,
        "published_at": None if draft else "2026-12-01T00:00:00Z",
        "assets": [{"name": name, "state": "uploaded", "size": 1} for name in files],
    }


def document(branch, rows="old buttons", launcher="old heading"):
    return (f"Intro\n\n{downloads.LAUNCHER_START}\n\n{launcher}\n\n{downloads.LAUNCHER_END}\n\n"
            f"Launcher buttons\n\n{downloads.START}\n\n{rows}\n\n{downloads.END}\n\n{branch} guide\n")


def file(branch, text):
    return {"sha": f"{branch}-blob", "content": base64.b64encode(text.encode()).decode()}


class DownloadTests(unittest.TestCase):
    def setUp(self):
        self.stable = release("v0.20.4", "Halo3-Setup.exe", "Halo3-x86_64.flatpak")
        self.beta = release("v1.0.0-beta.18", "Halo3-Windows-Portable.zip",
                            "Halo3-x86_64.AppImage", "Halo3-v1.0.0-beta.18-Linux-x86_64.tar.gz",
                            "Halo3-macos-arm64.dmg", "Halo3-macos-x86_64.dmg", beta=True)

    def test_selects_numbered_releases_and_actual_files(self):
        stable, beta = downloads.download_rows([
            release("v0.19.9", "Halo3-Setup.exe"),
            release("v1.0.0-beta.9", "Halo3-Setup.exe", beta=True),
            release("v1.0.0-beta.19", "Halo3-Setup.exe", beta=True, draft=True),
            release("v1.0.0-beta.20", "Halo3-Setup.exe"),
            release("v1.0.0", "Halo3-Setup.exe", beta=True),
            release("v2.0.0", "Halo3-Setup.exe.sha256"),
            release("halo-reloaded", "HaloReloaded-Setup.exe", beta=True),
            self.beta, self.stable,
        ])
        self.assertIn("/tag/v0.20.4", stable)
        self.assertIn("linux-flatpak.svg", stable)
        self.assertNotIn("macos-", stable)
        self.assertNotIn("flatpak", beta)
        self.assertIn("/tag/v1.0.0-beta.18", beta)
        self.assertIn("/download/v1.0.0-beta.18/Halo3-v1.0.0-beta.18-Linux-x86_64.tar.gz", beta)
        self.assertIn("macos-arm64.svg", beta)
        self.assertIn("macos-intel.svg", beta)
        self.assertEqual(beta.count("/download/"), 5)

    def test_android_apk_links_only_on_the_channel_that_ships_it(self):
        apk = "Halo3-Reloaded-Android-arm64.apk"
        for prerelease in (False, True):
            with self.subTest(prerelease=prerelease):
                tag = "v1.0.0-beta.19" if prerelease else "v1.0.0"
                new = release(tag, "Halo3-Setup.exe", apk, apk + ".sha256", beta=prerelease)
                stable, beta = downloads.download_rows([self.stable, self.beta, new])
                row, other = (beta, stable) if prerelease else (stable, beta)
                self.assertIn(f'/download/{tag}/{apk}"><img src="docs/readme/android-arm64.svg"', row)
                self.assertIn(f'alt="Download {tag} for Android · ARM64 APK"', row)
                self.assertEqual(row.count(".apk"), 1)
                self.assertNotIn("Android", other)

    def test_android_ignores_unfinished_apks_and_other_artifacts(self):
        apk = "Halo3-Reloaded-Android-arm64.apk"
        new = release("v1.0.0", "Halo3-Setup.exe", apk, apk + ".sha256",
                      "halo3-debug.apk", "Halo3-Android-arm64.apk")
        for state, size in (("starter", 1), ("uploaded", 0)):
            new["assets"][1].update(state=state, size=size)
            stable, _ = downloads.download_rows([new, self.beta])
            self.assertIn("/download/v1.0.0/Halo3-Setup.exe", stable)
            self.assertNotIn(".apk", stable)

    def test_newest_label_follows_publication_dates_not_version_order(self):
        self.beta["published_at"] = "2026-12-28T00:21:23Z"
        backfill = release("v0.19.0", "Halo3-Setup.exe")
        backfill["published_at"] = "2027-01-03T00:00:00Z"
        stable, beta = downloads.download_rows([self.beta, backfill, self.stable])
        self.assertIn('<h3 align="center">Standalone · Stable</h3>', stable)
        self.assertIn("1 Dec 2026", stable)
        self.assertNotIn("Newest", stable)
        self.assertIn('<h3 align="center">Standalone · Beta</h3>', beta)
        self.assertIn("28 Dec 2026", beta)
        self.assertIn("<strong>Newest</strong>", beta)

        self.stable["published_at"] = "2027-01-04T00:00:00Z"
        stable, beta = downloads.download_rows([self.beta, self.stable])
        self.assertIn("4 Jan 2027", stable)
        self.assertIn("<strong>Newest</strong>", stable)
        self.assertNotIn("Newest", beta)

    def test_same_day_shows_times_and_equal_instants_have_no_winner(self):
        self.beta["published_at"] = "2026-12-01T04:05:00+01:00"
        stable, beta = downloads.download_rows([self.stable, self.beta])
        self.assertIn("1 Dec 2026 at 00:00 UTC", stable)
        self.assertIn("1 Dec 2026 at 03:05 UTC", beta)
        self.assertIn("<strong>Newest</strong>", beta)
        self.stable["published_at"] = "2026-12-01T03:05:00Z"
        self.assertNotIn("Newest", "".join(downloads.download_rows([self.stable, self.beta])))

    @patch.object(downloads, "api")
    def test_launcher_updates_only_its_heading_and_never_competes_with_the_game(self, api):
        api.return_value = release("v1.6.0")
        heading = downloads.launcher_info()
        api.assert_called_once_with("releases/latest", repo=downloads.LAUNCHER)
        self.assertIn("halo-reloaded-launcher/releases/tag/v1.6.0", heading)
        self.assertIn("1 Dec 2026", heading)
        self.assertIn('<h3 align="center">Halo Reloaded launcher</h3>', heading)
        self.assertNotIn("<img", heading)
        self.assertNotIn("Newest", heading)
        updated = downloads.update(document("beta"), ["new buttons"], heading)
        self.assertEqual(updated, document("beta", "new buttons", heading))
        self.assertEqual(updated, downloads.update(updated, ["new buttons"], heading))

    @patch.object(downloads, "api")
    def test_unavailable_launcher_keeps_its_heading_without_blocking_game_updates(self, api):
        api.side_effect = [OSError("unavailable"), release("bad tag"), release("v2.0.0", draft=True)]
        for _ in range(3):
            self.assertIsNone(downloads.launcher_info())
        self.assertEqual(downloads.update(document("master"), ["new"], None), document("master", "new"))

    def test_missing_channel_or_unfinished_assets(self):
        self.beta["assets"][0]["state"] = "starter"
        self.beta["assets"][1]["size"] = 0
        _, row = downloads.download_rows([self.stable, self.beta])
        self.assertNotIn("windows-zip.svg", row)
        self.assertNotIn("linux-appimage.svg", row)
        with self.assertRaises(ValueError):
            downloads.download_rows([self.stable])

    def test_stable_platform_change_keeps_beta_separate(self):
        new = release("v1.0.0", "Halo3-macos-arm64.dmg", "Halo3-v1.0.0-Linux-x86_64.tar.gz")
        stable, beta = downloads.download_rows([new, self.beta, self.stable])
        self.assertIn("/download/v1.0.0/Halo3-macos-arm64.dmg", stable)
        self.assertIn("/download/v1.0.0/Halo3-v1.0.0-Linux-x86_64.tar.gz", stable)
        self.assertNotIn("flatpak", stable)
        self.assertNotIn("macos-intel", stable)
        self.assertIn("/download/v1.0.0-beta.18/Halo3-macos-x86_64.dmg", beta)

    @patch.object(downloads, "api")
    def test_checks_all_pages(self, api):
        api.side_effect = [[self.beta] * 100, [self.stable]]
        self.assertEqual(downloads.download_rows(downloads.releases()),
                         downloads.download_rows([self.stable, self.beta]))
        self.assertEqual(api.call_args_list, [call("releases?per_page=100&page=1"),
                                             call("releases?per_page=100&page=2")])

    @patch.object(downloads, "update_master")
    @patch.object(downloads, "api")
    def test_keeps_each_branch_and_avoids_empty_commits(self, api, master):
        rows = downloads.download_rows([self.stable, self.beta])
        expected = "\n\n".join(rows)
        branches = ("master", "beta")
        api.side_effect = [file(b, document(b)) for b in branches] + [{}]
        downloads.refresh(rows)
        master.assert_called_once()
        path, method, beta = api.call_args_list[-1].args
        self.assertEqual((path, method), ("contents/README.md", "PUT"))
        for branch, body in zip(branches, (master.call_args.args[0], beta), strict=True):
            self.assertEqual(body["branch"], branch)
            self.assertEqual(body["sha"], f"{branch}-blob")
            self.assertEqual(base64.b64decode(body["content"]).decode(), document(branch, expected))
        api.reset_mock()
        master.reset_mock()
        api.side_effect = [file(b, document(b, expected)) for b in branches]
        downloads.refresh(rows)
        self.assertEqual(api.call_args_list, [call(f"contents/README.md?ref={b}") for b in branches])
        master.assert_not_called()

    @patch.dict(os.environ, GITHUB_RUN_ID="42", GITHUB_RUN_ATTEMPT="1")
    @patch.object(downloads, "api")
    def test_only_a_successful_checked_commit_can_advance_master(self, api):
        branch = "check/readme-42-1"
        change = {"branch": "master", **file("master", "new README")}
        for head, result in [("tested", "success"), ("tested", "failure"), ("other", "success")]:
            api.reset_mock()
            api.side_effect = [
                {"object": {"sha": "base"}}, {},
                {"commit": {"sha": "tested", "parents": [{"sha": "base"}]}},
                {"workflow_run_id": 7, "html_url": "CI"},
                {"status": "completed", "conclusion": result, "head_sha": head},
                {"jobs": [{"name": "Hygiene", "conclusion": "success", "html_url": "job"},
                          {"name": "Optional", "conclusion": "skipped", "html_url": "skipped"}]},
                {}, {}, {},
            ]
            reported = call("statuses/tested", "POST",
                            {"state": "success", "context": "Hygiene", "target_url": "job"})
            advance = call("git/refs/heads/master", "PATCH", {"sha": "tested", "force": False})
            if head == "tested" and result == "success":
                downloads.update_master(change)
                self.assertEqual(api.call_args_list[-3:-1], [reported, advance])
                self.assertNotIn("Optional", str(api.call_args_list))
            else:
                with self.assertRaises(RuntimeError):
                    downloads.update_master(change)
                self.assertNotIn(advance, api.call_args_list)
                self.assertNotIn(reported, api.call_args_list)
            self.assertEqual(api.call_args_list[2], call("contents/README.md", "PUT", {**change, "branch": branch}))
            self.assertEqual(api.call_args_list[3], call("actions/workflows/ci.yml/dispatches", "POST", {"ref": branch}))
            self.assertEqual(api.call_args_list[-1], call(f"git/refs/heads/{branch}", "DELETE"))

    @patch.object(downloads, "api")
    def test_bad_markers_stop_both_writes(self, api):
        overlapping = downloads.LAUNCHER_START + downloads.START + downloads.LAUNCHER_END + downloads.END
        for invalid in ("", document("beta") * 2, overlapping, downloads.END + downloads.START):
            api.side_effect = [file("master", document("master")), file("beta", invalid)]
            with self.assertRaises(ValueError):
                downloads.refresh(["new"])
            self.assertTrue(all(len(request.args) == 1 for request in api.call_args_list))


if __name__ == "__main__":
    unittest.main()
