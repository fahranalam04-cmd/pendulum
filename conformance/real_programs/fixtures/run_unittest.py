"""Run one of CPython's own test modules and print a summary that does not
depend on timing: counts, then the ids of tests that failed, errored or were
skipped. Usage: run_unittest.py test.test_int"""
import io
import sys
import unittest

name = sys.argv[1]
suite = unittest.defaultTestLoader.loadTestsFromName(name)
result = unittest.TextTestRunner(stream=io.StringIO(), verbosity=0).run(suite)
print(name, "ran", result.testsRun, "failures", len(result.failures),
      "errors", len(result.errors), "skipped", len(result.skipped))
for kind, items in (("FAIL", result.failures), ("ERROR", result.errors)):
    for test_id in sorted(str(test.id()) if hasattr(test, "id") else str(test) for test, _ in items):
        print(kind, test_id)
for test_id, reason in sorted((test.id(), reason) for test, reason in result.skipped):
    print("SKIP", test_id, "--", reason)
sys.exit(0 if result.wasSuccessful() else 1)
