#!/usr/bin/env python3
"""Compare mapped checker findings in both directions, with explicit exceptions."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from collections import defaultdict
from checker_parity_fixtures import generate

ROOT = Path(__file__).resolve().parents[1]
FINDING = re.compile(r'^(Error|Warning|Warn):\s*\(([^)]+:[^).]+\.[^)]+)\)\s*(.*)$', re.M)
ANSI = re.compile(r'\x1b\[[0-9;]*m')
# usda 1.2 VtArrayEdit values: `= edit [ ... ]`.
NEWER_SYNTAX = re.compile(r'=\s*edit\s*\[')


def vendor_only(name):
    """Validators a vendor added to its own USD distribution (Apple's usdchecker on macOS
    registers e.g. usdShadeValidators:AaplConstantOcclusionValidator). They are not part of
    OpenUSD, so neither their registration nor their findings are compared."""
    return name.split(':', 1)[-1].startswith('Aapl')


def run(command, timeout, retries=0):
    # The reference build aborts (SIGABRT) now and then on valid input; `retries`
    # repeats only that case. A deterministic crash still fails.
    for attempt in range(retries + 1):
        p = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
        if p.returncode >= 0: break
    if p.returncode < 0: raise RuntimeError(f'process crashed: {command}: {p.returncode}')
    return p, ANSI.sub('', p.stdout + '\n' + p.stderr)


MATERIALX_PROBE = """#usda 1.0
def Shader "Probe"
{
    uniform token info:id = "ND_standard_surface_surfaceshader"
}
"""


def reference_has_materialx(usdchecker, directory, timeout):
    """True when the reference build resolves MaterialX shader ids and .mtlx references.
    Without it the reference reports findings that depend on the reference build, not on the
    input; those are skipped and counted. An installed usdMtlx plugin is not proof: it may
    fail to load, or lack the MaterialX libraries, so ask the build itself."""
    probe = directory/'materialx-probe.usda'
    probe.write_text(MATERIALX_PROBE)
    _, text = run([usdchecker, '--skipVariants', str(probe)], timeout, retries=2)
    probe.unlink()
    return "'ND_standard_surface_surfaceshader'" not in text


def registered_validators(usdchecker, timeout):
    """The reference's return code, output, and registered validator names."""
    p, text = run([usdchecker, '--dumpRules'], timeout)
    return p, text, set(re.findall(r'^\[([^\]]+)\]:', text, re.M))


def find_reference(mapped_validators, timeout):
    """Of the OpenUSD builds next to the repository, the one that registers most of the
    mapped validators: an older build misses findings that newer ones report, which would
    look like LightUSD errors. Else the usdchecker on PATH."""
    best, best_count = None, 0
    for parent in (ROOT.parent/'OpenUSD', ROOT/'ref', ROOT.parents[1]/'OpenUSD'):
        for candidate in sorted(parent.glob('dist*/bin/usdchecker')):
            try:
                _, _, names = registered_validators(str(candidate), timeout)
            except (OSError, RuntimeError, subprocess.TimeoutExpired):
                continue
            if len(names & mapped_validators) > best_count:
                best, best_count = str(candidate), len(names & mapped_validators)
        if best: return best
    return shutil.which('usdchecker')


def environment_only(error, message, has_materialx):
    if has_materialx: return False
    if error == 'usdShadeValidators:ShaderSdrCompliance.MissingShaderIdInRegistry':
        return re.search(r"shaderId 'ND_", message) is not None
    if error == 'usdValidation:CompositionErrorTest.CompositionError':
        return '.mtlx' in message
    return False


def prim_path(path):
    return path.split('.', 1)[0]


def matches_site(message, issue, scope):
    if scope == 'layer': return True
    sites = re.findall(r'<(/[^>\s]*)>', message)
    sites += re.findall(r'(?:prim path:|[Pp]rim:|prim|path|jointPrim)\s+[\'\"]?(/[^\s,;\'\"<>]+)', message)
    sites += re.findall(r'(?:for|at) (/[^\s,;]+)', message)
    sites += re.findall(r'\((/[^)\s]+)\)', message)
    if not sites: raise RuntimeError('cannot extract reference site: ' + message)
    actual = prim_path(issue['location'])
    for site in sites:
        expected = prim_path(site.rstrip('.'))
        if actual == expected: return True
        if scope == 'subtree' and actual.startswith(expected + '/'): return True
    return False


def compare_findings(findings, issues, mapping):
    """Return unmatched reference findings and LightUSD issues at the mapped scopes."""
    by_rule = defaultdict(list)
    for index, issue in enumerate(issues):
        by_rule[issue['ruleId']].append(index)
    matched, missing = set(), []
    for severity, error, message in findings:
        row = mapping.get(error)
        if row is None:
            missing.append(['unmapped error', error])
            continue
        expected = 'error' if severity == 'Error' else 'warning'
        matches = {
            index for rule in row['rules'] for index in by_rule[rule]
            if issues[index]['severity'] == expected and matches_site(message, issues[index], row['site'])
        }
        matched.update(matches)
        if not matches:
            missing.append(['missing matching finding/site/severity', error, message])
    return missing, [issue for index, issue in enumerate(issues) if index not in matched]


def difference_key(fixture, issue):
    return fixture, issue['ruleId'], issue['location'], issue['severity']


def load_exceptions(path, mapped_rules):
    data = json.loads(path.read_text(encoding='utf-8'))
    only, known = data['lightusdOnly'], {}
    for rule, reason in only.items():
        if rule in mapped_rules or not reason.strip():
            raise ValueError(f'invalid LightUSD-only exception: {rule}')
    for row in data['knownDifferences']:
        key = difference_key(row['fixture'], row)
        if key in known or row['ruleId'] not in mapped_rules or not row['reason'].strip():
            raise ValueError(f'invalid or duplicate mapped exception: {key}')
        known[key] = row
    return only, known


def fixture_key(fixture, generated):
    if fixture.parent == generated:
        return 'generated/' + fixture.name
    if ROOT in fixture.parents:
        return fixture.relative_to(ROOT).as_posix()
    return None


def reverse_exception(key, issue, only, known, unavailable, has_materialx, *,
                      apple_system_checker=False):
    rule = issue['ruleId']
    if rule in only:
        return 'allowedLightUsdOnly', only[rule]
    row = known.get(difference_key(key, issue))
    if (row and (not row.get('requiresMissingMaterialX') or not has_materialx)
            and (not row.get('appleSystemCheckerOnly') or apple_system_checker)):
        return 'knownLightUsdDifferences', row['reason']
    if rule in unavailable:
        return 'skippedUnavailableValidators', 'No mapped reference validator is registered'
    return None


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--usdchecker', default=os.environ.get('USDCHECKER_PATH'))
    p.add_argument('--lusdchecker', default=os.environ.get('LUSDCHECKER_PATH', str(ROOT/'build_ninja/lusdchecker')))
    p.add_argument('--fixtures', action='append', type=Path)
    p.add_argument('--require-reference', action='store_true', default=os.environ.get('REQUIRE_USDCHECKER') == '1')
    p.add_argument('--timeout', type=float, default=30)
    p.add_argument('--report', type=Path)
    p.add_argument('--generated-only', action='store_true')
    a = p.parse_args()
    if not a.usdchecker:
        mapped = json.loads((ROOT/'tools/lusdchecker/reference-errors.json').read_text())['errors']
        a.usdchecker = find_reference({key.rsplit('.', 1)[0] for key in mapped}, a.timeout)
    if not a.usdchecker or not Path(a.usdchecker).is_file():
        if a.require_reference: p.error('reference usdchecker is required')
        print('SKIP: reference usdchecker unavailable'); return 0
    with tempfile.TemporaryDirectory(prefix='checker-parity-') as generated:
        return check(a, Path(generated))


def check(a, generated):
    manifest = json.loads((ROOT/'tools/lusdchecker/reference-errors.json').read_text())
    mapping = manifest['errors']
    validators_by_rule = defaultdict(set)
    for error, row in mapping.items():
        for rule in row['rules']:
            validators_by_rule[rule].add(error.rsplit('.', 1)[0])
    only, known = load_exceptions(ROOT/'tests/checker-parity-exceptions.json', validators_by_rule)
    reference, inventory_text, inventory = registered_validators(a.usdchecker, a.timeout)
    if reference.returncode:
        if not a.require_reference and re.search(r"No module named '?pxr", inventory_text):
            print('SKIP: reference usdchecker cannot import pxr'); return 0
        raise RuntimeError('reference rule inventory failed: ' + inventory_text)
    mapped_validators = {key.rsplit('.', 1)[0] for key in mapping}
    vendor = sorted(v for v in inventory if vendor_only(v))
    inventory -= set(vendor)
    unknown = inventory - mapped_validators
    if unknown: raise RuntimeError('unmapped reference validators: ' + ', '.join(sorted(unknown)))
    unavailable = {rule for rule, validators in validators_by_rule.items() if not validators & inventory}
    directories = a.fixtures or [Path(os.environ.get('FIXTURE_DIR', ROOT/'tests/usda')), ROOT/'tools/lusdchecker/testdata', ROOT/'tests/feat/lusdchecker']
    if a.generated_only: directories = []
    fixtures = sorted({f.resolve() for d in directories for f in (d.rglob('*') if d.is_dir() else [d])
                       if f.is_file() and f.suffix.lower() in ('.usd', '.usda', '.usdc', '.usdz')})
    if not fixtures and not a.generated_only: raise RuntimeError('empty fixture corpus')
    fixtures += generate(generated)
    if not fixtures: raise RuntimeError('empty fixture corpus')
    failures, observed, checked, newer_syntax = [], set(), 0, []
    has_materialx, env_skipped = reference_has_materialx(a.usdchecker, generated, a.timeout), []
    apple_system_checker = (
        sys.platform == 'darwin'
        and Path(a.usdchecker).resolve() == Path('/usr/bin/usdchecker')
    )
    reverse_skips = {name: [] for name in (
        'allowedLightUsdOnly', 'knownLightUsdDifferences', 'skippedUnavailableValidators')}
    for fixture in fixtures:
        try:
            ref, text = run([a.usdchecker, '--skipVariants', str(fixture)], a.timeout, retries=2)
            out, _ = run([a.lusdchecker, '--json', '--usdchecker-compat', '--composed', '--skip-variants', str(fixture)], a.timeout)
            report = json.loads(out.stdout)
            if out.returncode not in (0, 1, 2): raise RuntimeError('unexpected checker status')
            findings = FINDING.findall(text)
            if not findings and ref.returncode:
                if 'Failed to open stage' in text or 'Failed to open layer' in text:
                    # Both tools must reject the input. A reader may defer a
                    # malformed authored opinion to semantic validation.
                    rejected = out.returncode in (1, 2) and any(i['severity'] == 'error' for i in report['issues'])
                    if not rejected and NEWER_SYNTAX.search(fixture.read_text(errors='replace')):
                        # usda 1.2 array edits postdate older reference builds
                        # (e.g. the OpenUSD in CI); LightUSD parses them, so a
                        # reference parse failure says nothing about parity.
                        newer_syntax.append(str(fixture)); continue
                    if not rejected:
                        failures.append([str(fixture), 'reference parse failure was not rejected', out.returncode])
                    checked += 1; continue
                raise RuntimeError('reference failed without recognizable diagnostics: ' + text[-1000:])
            if not findings and 'Success!' not in text and 'Success with warnings' not in text:
                raise RuntimeError('reference produced no validation result: ' + text[-1000:])
            if out.returncode == 2:
                failures.append([str(fixture), 'checker could not validate reference-readable input', report.get('issues')])
                checked += 1; continue
            comparable = []
            for severity, error, message in findings:
                if vendor_only(error):
                    continue
                if environment_only(error, message, has_materialx):
                    env_skipped.append([str(fixture), error]); continue
                observed.add(error)
                comparable.append((severity, error, message))
            excluded_failure = (any(f[0] == 'Error' for f in findings)
                                and not any(f[0] == 'Error' for f in comparable))
            missing, extras = compare_findings(comparable, report['issues'], mapping)
            failures.extend([str(fixture), *row] for row in missing)
            key = fixture_key(fixture, generated)
            for issue in extras:
                exception = reverse_exception(
                    key, issue, only, known, unavailable, has_materialx,
                    apple_system_checker=apple_system_checker,
                )
                finding = {field: issue[field] for field in ('ruleId', 'location', 'severity', 'message')}
                if exception:
                    kind, reason = exception
                    reverse_skips[kind].append(dict(finding, fixture=key or str(fixture), reason=reason))
                else:
                    failures.append([str(fixture), 'unexpected LightUSD finding', finding])
            if fixture.parent == generated and fixture.stem in ('clean', 'physics-valid'):
                if (ref.returncode != 0 and not excluded_failure) or out.returncode != 0:
                    failures.append([str(fixture), 'positive reference fixture failed', ref.returncode, out.returncode])
            if ref.returncode == 1 and out.returncode != 1 and not excluded_failure:
                failures.append([str(fixture), 'reference failure did not fail checker', out.returncode])
            if out.returncode == 1 and not any(i['severity'] == 'error' for i in report['issues']):
                failures.append([str(fixture), 'checker failed without an error finding'])
            checked += 1
        except (RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
            failures.append([str(fixture), 'harness failure', str(error)])
    summary = {'referenceCommit': manifest['referenceCommit'], 'fixtures': checked,
               'registeredValidators': sorted(inventory), 'observedErrors': sorted(observed),
               'unexercisedErrors': sorted(set(mapping)-observed), 'failures': failures,
               'skippedNewerSyntax': newer_syntax, 'referenceHasMaterialX': has_materialx,
               'skippedReferenceEnvironment': env_skipped,
               'skippedVendorValidators': vendor, **reverse_skips}
    if a.report: a.report.write_text(json.dumps(summary, indent=2)+'\n')
    missing_validators = sorted(v for v in mapped_validators - inventory if not vendor_only(v))
    print(f'Reference: {a.usdchecker}')
    if missing_validators:
        print('Validators this reference does not register (older OpenUSD than the mapping?): '
              + ', '.join(missing_validators))
    print(f'Checker parity: {checked} fixtures, {len(inventory)} validators, {len(observed)} observed error IDs, {len(failures)} failures')
    if newer_syntax:
        print(f'Skipped {len(newer_syntax)} fixture(s) using syntax the reference cannot parse: ' + ', '.join(newer_syntax))
    if env_skipped:
        print(f'Skipped {len(env_skipped)} reference finding(s) that need MaterialX support the reference build lacks '
              f'(build usdMtlx into the reference to compare them)')
    if vendor:
        print('Not compared (vendor validators outside OpenUSD): ' + ', '.join(vendor))
    for name, findings in reverse_skips.items():
        if findings:
            print(f'{name}: {len(findings)} findings')
    for failure in failures: print(json.dumps(failure))
    return int(bool(failures))


if __name__ == '__main__': sys.exit(main())
