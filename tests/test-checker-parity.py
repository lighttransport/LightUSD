#!/usr/bin/env python3
"""Exercise checker parity without requiring an OpenUSD installation."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    'checker_parity', Path(__file__).with_name('checker-parity.py'))
parity = importlib.util.module_from_spec(spec)
spec.loader.exec_module(parity)

JOINT = 'usdPhysicsValidators:PhysicsJointChecker'
TARGET = JOINT + '.JointInvalidPrimRel'
COUNT = JOINT + '.JointMultiplePrimsRel'
ISSUE = dict(ruleId='physics.joint.bodyTarget', location='/World/J',
             severity='error', message='Joint body target does not resolve')
MAPPING = {
    TARGET: dict(rules=['physics.joint.bodyTarget', 'physics.joint.body'], site='prim'),
    COUNT: dict(rules=['physics.joint.body'], site='prim'),
}
FINDING = ('Error', TARGET, 'Joint (/World/J) body target is absent')


class CheckerParityTest(unittest.TestCase):
    def test_missing_finding(self):
        missing, extras = parity.compare_findings([FINDING], [], MAPPING)
        self.assertEqual(missing[0][0], 'missing matching finding/site/severity')
        self.assertFalse(extras)

    def test_wrong_site_with_matching_peer(self):
        wrong = dict(ISSUE, location='/World/Other')
        self.assertEqual(parity.compare_findings([FINDING], [ISSUE, wrong], MAPPING), ([], [wrong]))

    def test_wrong_severity(self):
        warning = dict(ISSUE, severity='warning')
        missing, extras = parity.compare_findings([FINDING], [warning], MAPPING)
        self.assertTrue(missing)
        self.assertEqual(extras, [warning])

    def test_many_to_many_mapping(self):
        body = dict(ISSUE, ruleId='physics.joint.body', location='/World/J.physics:body0')
        count = ('Error', COUNT, 'Joint (/World/J) has too many targets')
        self.assertEqual(parity.compare_findings([FINDING, count], [ISSUE, body], MAPPING), ([], []))

    def test_exact_known_difference(self):
        fixture = 'tests/usda/validation/checker-physics/physics-off-stage.usda'
        row = dict(ISSUE, reason='Test exception', requiresMissingMaterialX=True)
        known = {parity.difference_key(fixture, row): row}
        self.assertEqual(parity.reverse_exception(fixture, ISSUE, {}, known, set(), False),
                         ('knownLightUsdDifferences', 'Test exception'))
        for field, value in [('ruleId', 'physics.joint.body'), ('location', '/Elsewhere'),
                             ('severity', 'warning')]:
            self.assertIsNone(parity.reverse_exception(fixture, dict(ISSUE, **{field: value}),
                                                       {}, known, set(), False))
        self.assertIsNone(parity.reverse_exception(None, ISSUE, {}, known, set(), False))
        self.assertIsNone(parity.reverse_exception(fixture, ISSUE, {}, known, set(), True))

    def test_removed_materialx_node_is_known_with_and_without_materialx(self):
        path = parity.ROOT / 'tests/checker-parity-exceptions.json'
        mapping = json.loads((parity.ROOT / 'tools/lusdchecker/reference-errors.json').read_text())
        mapped_rules = {rule for entry in mapping['errors'].values() for rule in entry['rules']}
        only, known = parity.load_exceptions(path, mapped_rules)
        issue = dict(ruleId='shade.shader.id', location='/World/Material/Graph/Swizzle.info:id',
                     severity='error')
        for has_materialx in (False, True):
            with self.subTest(has_materialx=has_materialx):
                exception = parity.reverse_exception(
                    'tests/usda/lusdview-materialx-swizzle.usda', issue, only, known, set(), has_materialx)
                self.assertEqual(exception[0], 'knownLightUsdDifferences')

    def test_apple_system_checker_difference_only_applies_to_exact_extra(self):
        fixtures = {
            'generated/collection-target.usda':
                ('shade.collection.binding', '/World.material:binding:collection:test'),
            'tools/lusdchecker/testdata/arkit-violations.usda':
                ('shade.material.binding', '/Asset/Body.material:binding'),
        }
        path = parity.ROOT / 'tests/checker-parity-exceptions.json'
        mapping = json.loads((parity.ROOT / 'tools/lusdchecker/reference-errors.json').read_text())
        mapped_rules = {rule for entry in mapping['errors'].values() for rule in entry['rules']}
        only, known = parity.load_exceptions(path, mapped_rules)
        for fixture, (rule, location) in fixtures.items():
            with self.subTest(fixture=fixture):
                issue = dict(ruleId=rule, location=location, severity='error')
                self.assertIsNone(parity.reverse_exception(fixture, issue, only, known, set(), False))
                exception = parity.reverse_exception(
                    fixture, issue, only, known, set(), False, apple_system_checker=True,
                )
                self.assertEqual(exception[0], 'knownLightUsdDifferences')
                self.assertIsNone(parity.reverse_exception(
                    'generated/other.usda', issue, only, known, set(), False, apple_system_checker=True,
                ))
                self.assertIsNone(parity.reverse_exception(
                    fixture, dict(issue, severity='warning'), only, known, set(), False, apple_system_checker=True,
                ))

    def test_off_stage_fixture_rejects_injected_finding(self):
        fixture = parity.ROOT / 'tests/usda/validation/checker-physics/physics-off-stage.usda'
        argv = [parity.__file__, '--fixtures', str(fixture), '--usdchecker', parity.__file__]

        def run(command, timeout, retries=0):
            if '--dumpRules' in command:
                return subprocess.CompletedProcess(command, 0), f'[{JOINT}]:'
            if '--skipVariants' in command:
                return subprocess.CompletedProcess(command, 0), 'Success!'
            report = json.dumps({'issues': [dict(ISSUE, location='/Overridden/J')]})
            return subprocess.CompletedProcess(command, 1, stdout=report), report

        stdout = io.StringIO()
        with patch.object(parity.sys, 'argv', argv), patch.object(parity, 'run', run), \
                patch.object(parity, 'generate', return_value=[]), contextlib.redirect_stdout(stdout):
            self.assertEqual(parity.main(), 1)
        self.assertIn('unexpected LightUSD finding', stdout.getvalue())
        self.assertIn('/Overridden/J', stdout.getvalue())


if __name__ == '__main__':
    unittest.main()
