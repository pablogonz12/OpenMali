#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receipt acceptance only. Never import or launch bench2, DroidDeck, or a phone."""

import ast
import json
from pathlib import Path
import re
from types import SimpleNamespace
import unittest


def receipt_consumer():
    script = Path(__file__).with_name("bench2")
    source = ast.parse(script.read_text(encoding="utf-8"), filename=str(script))
    phone, = (node for node in source.body if isinstance(node, ast.ClassDef) and node.name == "Phone")
    run, = (node for node in phone.body if isinstance(node, ast.FunctionDef) and node.name == "run")
    scope = {"os": SimpleNamespace(environ={}), "json": json, "re": re, "DL": "/synthetic", "PIN": [""]}
    exec(compile(ast.Module(body=[run], type_ignores=[]), str(script), "exec"), scope)
    return scope["run"]


def result(pass_value=True):
    return json.dumps({"mdbench": {"fps": 400}, "pass": pass_value}, separators=(",", ":"))


class CompletionTests(unittest.TestCase):
    def consume(self, text, transport=0, object_stdout=True):
        calls = []

        def fake_ctl(*args, **kwargs):
            calls.append((args, kwargs))
            stdout = {"text": text} if object_stdout else text
            return transport, json.dumps({"stdout": stdout})

        reply = receipt_consumer()(SimpleNamespace(ctl=fake_ctl), "ours",
                                   {"scene": "synthetic", "wsi": "--headless"}, "fixture", 5)
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][0][0], "guest")
        return reply

    def test_completed_boolean_receipt(self):
        for object_stdout in (True, False):
            with self.subTest(object_stdout=object_stdout):
                row, reason = self.consume("diagnostic\n" + result() + "\n__rc=0\n\n",
                                           object_stdout=object_stdout)
                self.assertEqual(row, {"mdbench": {"fps": 400}, "pass": True})
                self.assertEqual(reason, "")

    def test_nonzero_transport_cannot_be_overridden_by_success(self):
        for code in (1, 124):
            row, reason = self.consume(result() + "\n__rc=0\n", transport=code)
            self.assertIsNone(row)
            self.assertIn(f"transport failed (exit {code})", reason)

    def test_producer_exit_must_be_unique_zero_and_final(self):
        receipt = result()
        for text in (
            receipt,
            receipt + "\n__rc=7",
            receipt + "\n__rc=bad",
            receipt + "\n__rc=0\n__rc=0",
            "__rc=7\n" + receipt + "\n__rc=0",
            "__rc=0\n" + receipt,
            receipt + "\n__rc=0\nlate diagnostic",
        ):
            with self.subTest(text=text):
                row, reason = self.consume(text)
                self.assertIsNone(row)
                self.assertIn("producer", reason)

    def test_only_structured_boolean_true_is_success(self):
        for status in (False, "false", "true", 1, None):
            with self.subTest(status=status):
                row, reason = self.consume(result(status) + "\n__rc=0")
                self.assertIsNone(row)
                self.assertIn("not boolean true", reason)
        row, reason = self.consume('{"mdbench":{"fps":400}}\n__rc=0')
        self.assertIsNone(row)
        self.assertIn("not boolean true", reason)
        row, reason = self.consume('{"mdbench":null,"pass":true}\n__rc=0')
        self.assertIsNone(row)
        self.assertIn("invalid mdbench result", reason)


if __name__ == "__main__":
    unittest.main()
