"""Offline regression tests for the source gate, with injected porting mistakes."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import check_crosspoint as cp


class CompatibilityTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.policy = json.loads(cp.POLICY.read_text())
        cls.ref = cls.policy["baseline"]
        cls.upstream = cp.sources(cls.ref)
        cls.product = cp.sources(None)

    def faults(self, path, old="", new=""):
        paths, files = self.product
        files = files.copy()
        if old:
            self.assertIn(old, files[path])
            files[path] = files[path].replace(old, new)
        else:
            self.assertIn(path, paths)
            paths = paths - {path}
            files.pop(path, None)
        with patch.object(cp, "sources", side_effect=[self.upstream, (paths, files)]):
            return cp.audit(self.ref, None, self.policy)["failures"]

    def test_real_tree_and_deleted_activity(self):
        self.assertEqual(cp.audit(self.ref, None, self.policy)["failures"], [])
        path = "src/activities/reader/EpubReaderActivity.cpp"
        self.assertIn("activity:EpubReaderActivity", self.faults(path))

    def test_menu_registration_and_handler_are_independent(self):
        findings = self.faults(cp.MENU, "items.push_back({MenuAction::GO_HOME,", "unused({MenuAction::GO_HOME,")
        self.assertIn("menu:GO_HOME", findings)
        self.assertNotIn("handler:GO_HOME", findings)
        self.assertIn("handler:GO_HOME", self.faults(cp.EPUB, "case EpubReaderMenuActivity::MenuAction::GO_HOME:"))

    def test_shortcuts_cannot_hide_a_missing_gesture(self):
        self.assertIn("Pocket Daily edge", self.faults(cp.INPUT, ": wasBottomEdgeUpSwipe()", ": false"))

    def test_pocket_library_and_custom_header(self):
        self.assertIn("Pocket Daily menu-library", self.faults(cp.EPUB, "activityManager.goToLibrary();"))
        self.assertIn("Pocket Daily KOReader headers", self.faults(
            "src/activities/settings/KOReaderSettingsActivity.cpp", "KOREADER_STORE.setCustomHeader("))

    def test_route_methods_and_table_syntax(self):
        path = "src/network/CrossPointWebServer.cpp"
        self.assertIn("route:/api/status GET", self.faults(path, '"/api/status", HTTP_GET', '"/api/status", HTTP_POST'))
        table = cp.inventory({path}, {path: '{"/api/status", HTTP_GET, handler, nullptr}'})
        self.assertIn("route:/api/status GET", table)

    def test_persisted_values_and_setting(self):
        self.assertIn("option:SLEEP=1", self.faults("src/CrossPointSettings.h", "SLEEP = 1,", "SLEEP = 91,"))
        self.assertIn("setting:SHORT_PWR_BTN", self.faults("src/SettingsList.h", "STR_SHORT_PWR_BTN"))

    def test_key_change_without_label_change(self):
        errors = self.faults("src/SettingsList.h", '"readerMenuStyle"', '"renamedMenu"')
        self.assertIn("registry difference changed readerMenuStyle", errors)

    def test_recovered_feature_requires_decision_cleanup(self):
        record = {"deferred": {"items": ["x"], "reason": "old engine"}}
        self.assertEqual(cp.compare({"x": 1}, {"x": 1}, record)["stale"], ["x"])
        with self.assertRaises(ValueError):
            cp.compare({}, {}, dict(record, duplicate=record["deferred"]))
        with self.assertRaises(ValueError):
            cp.compare({}, {}, {"x": {"reason": "", "items": ["x"]}})

    def test_new_upstream_header_without_menu_changes(self):
        with tempfile.TemporaryDirectory() as folder:
            initial = Path.cwd()
            os.chdir(folder)
            try:
                cp.git("init", "-q")
                path = "src/something.h"
                Path("src").mkdir()
                def revision(value):
                    Path(path).write_text(value)
                    cp.git("add", path)
                    cp.git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                           "-c", "commit.gpgSign=false", "commit", "-qm", "fixture")
                    return cp.commit("HEAD")
                old = revision("old")
                update = revision("fix")
                pending, errors = cp.port_delta(old, update, {path}, {})
                self.assertTrue(errors)
                review = {path: {"upstream": pending[path], "reason": "alternative implementation"}}
                self.assertFalse(cp.port_delta(old, update, {path}, review)[1])
                self.assertTrue(cp.port_delta(old, revision("another fix"), {path}, review)[1])
                self.assertEqual(cp.port_delta(old, update, set(), {}), ({}, []))
            finally:
                os.chdir(initial)
