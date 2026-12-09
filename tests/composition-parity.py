#!/usr/bin/env python3
"""Opt-in two-way OpenUSD/LightUSD composition and physics comparisons."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


# These cases exercise paths containing variant selections in composition
# arcs or relocates. LightUSD rejects those paths at the parser boundary.
MUSEUM_PARSE_SKIPS = {
    'BasicInherits': 'Composition-arc paths cannot contain variant selections',
    'ErrorRelocateWithVariantSelection': 'Relocates paths cannot contain variant selections',
    'SubrootReferenceAndVariants': 'Composition-arc paths cannot contain variant selections',
}
USD_SUFFIXES = {'.usd', '.usda', '.usdc', '.usdz'}
PHYSICS_PREFIXES = ('physics:', 'drive:', 'limit:', 'state:')
STOCK_JOINT_RULES = {
    'JointInvalidPrimRel': 'physics.joint.bodyTarget',
    'JointRelNotXformable': 'physics.joint.bodyTarget',
    'JointMultiplePrimsRel': 'physics.joint.bodyCount',
    'JointNoEnabledRigidBody': 'physics.joint.noEnabledRigidBody',
}


def invoke(command, timeout, allowed=(0,)):
    result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
    if result.returncode not in allowed:
        raise RuntimeError(f'{Path(command[0]).name} exited {result.returncode}: '
                           f'{result.stderr[-1500:]}')
    return result


def compare(expected, actual, what):
    if expected == actual:
        return
    if isinstance(expected, dict) and isinstance(actual, dict):
        keys = sorted(expected.keys() | actual.keys())
        changes = [(key, expected.get(key), actual.get(key)) for key in keys
                   if key not in expected or key not in actual or expected[key] != actual[key]]
        raise RuntimeError(f'{what}: {len(changes)} differences (path, expected, actual): '
                           f'{changes[:8]}')
    raise RuntimeError(f'{what}: missing {sorted(expected - actual)[:12]}, '
                       f'unexpected {sorted(actual - expected)[:12]}')


def stock_stage(path):
    from pxr import Usd
    stage = Usd.Stage.Open(str(path))
    if not stage:
        raise RuntimeError('OpenUSD could not open the stage')
    return stage


def museum_targets(stage):
    from pxr import Usd
    targets = {}
    for prim in stage.Traverse(Usd.TraverseInstanceProxies()):
        for prop in prim.GetAuthoredProperties():
            paths = prop.GetTargets() if isinstance(prop, Usd.Relationship) else prop.GetConnections()
            if paths:
                targets[str(prop.GetPath())] = tuple(map(str, paths))
    return targets


def museum_case(path, args):
    from pxr import Sdf, Usd
    flatten = [args.lusdcat, '-f', '--compose-threads', '1',
               '--instance-mode', 'prototypes']
    result = invoke([*flatten, path], args.timeout, (0, 1))
    reason = MUSEUM_PARSE_SKIPS.get(path.parent.name)
    if result.returncode == 1 and reason and reason in result.stderr:
        return reason
    if result.returncode:
        raise RuntimeError(result.stderr[-1500:])
    stock = museum_targets(stock_stage(path))
    def read_flattened(text):
        layer = Sdf.Layer.CreateAnonymous('.usda')
        if not layer.ImportFromString(text):
            raise RuntimeError('OpenUSD could not reparse the flattened stage')
        return museum_targets(Usd.Stage.Open(layer))

    compare(stock, read_flattened(result.stdout), 'relationship and connection targets')
    if path.parent.name == 'TrickyRelocatedTargetInVariant':
        with tempfile.TemporaryDirectory(prefix='lightusd-variant-targets-') as tmp:
            copied = Path(tmp) / 'case'
            shutil.copytree(path.parent, copied)
            for extension in ('usda', 'usdc'):
                rewritten = copied / ('rewritten.' + extension)
                invoke([args.lusdcat, '--rewrite-layer', copied / path.name,
                        '-o', rewritten], args.timeout)
                result = invoke([*flatten, rewritten], args.timeout)
                compare(stock, read_flattened(result.stdout), extension + ' rewrite targets')
    return None


def simready_roots(directory):
    for manifest in sorted(directory.glob('*/.metadata/com.nvidia.simready.root_usds.json')):
        for entry in json.loads(manifest.read_text())['entries']:
            yield manifest.parent.parent / entry


def physics_facts(path, args):
    def dump(engine):
        output = invoke([args.test_composition, '--physics-facts', engine, path], args.timeout)
        data = json.loads(output.stdout)
        for prim in data.values():
            prim['schemas'].sort()
            prim['properties'].sort()
        return data

    pcp = dump('pcp')
    if args.compare_compositor:
        compare(dump('compositor'), pcp, 'Compositor vs PCP prim and physics facts')
    from pxr import Usd
    stage = stock_stage(path)
    stock = {}
    for prim in stage.Traverse(Usd.TraverseInstanceProxies()):
        # GetAppliedSchemas filters out unregistered names (e.g. SimReady's
        # PhysicsJointStateAPI). Compose the authored metadata with stock Sdf
        # list ops so unknown authored schemas are compared in both directions.
        authored = []
        for spec in reversed(prim.GetPrimStack()):
            if spec.HasInfo('apiSchemas'):
                authored = spec.GetInfo('apiSchemas').ApplyOperations(authored)
        schemas = sorted(s for s in authored if s.startswith('Physics'))
        if schemas:
            stock[str(prim.GetPath())] = schemas
    compare(stock, {k: v['schemas'] for k, v in pcp.items() if v['schemas']},
            'OpenUSD vs PCP applied physics schemas')


def joint_case(path, args):
    from pxr import UsdValidation
    # ValidationContext is local to the job. Plugin registration is shared by
    # the reference library, but the stage and findings are per input.
    validator = UsdValidation.ValidationRegistry().GetOrLoadValidatorByName(
        'usdPhysicsValidators:PhysicsJointChecker')
    if not validator:
        raise RuntimeError('OpenUSD PhysicsJointChecker validator unavailable')
    stage = stock_stage(path)
    expected = set()
    for error in UsdValidation.ValidationContext([validator]).Validate(stage):
        rule = STOCK_JOINT_RULES[error.GetIdentifier().rsplit('.', 1)[-1]]
        severity = str(error.GetType()).rsplit('.', 1)[-1].lower()
        if severity == 'warn':
            severity = 'warning'
        for site in error.GetSites():
            prim = site.GetPrim()
            if not prim:
                raise RuntimeError(f'Joint finding has no prim site: {error.GetIdentifier()}')
            expected.add((rule, str(prim.GetPath()), severity))
    output = invoke([args.lusdchecker, '--composed', '--skip-variants',
                     '--groups', 'physics', '--usdchecker-compat', '--json', path],
                    args.timeout, (0, 1))
    actual = set()
    for issue in json.loads(output.stdout)['issues']:
        rule = issue['ruleId']
        if rule in STOCK_JOINT_RULES.values():
            actual.add((rule, issue['location'].split('.', 1)[0], issue['severity']))
    compare(expected, actual, 'joint findings')


def instance_case(args):
    with tempfile.TemporaryDirectory(prefix='lightusd-instance-parity-') as tmp:
        root = Path(tmp)
        (root / 'body.usda').write_text("""#usda 1.0
def Xform "Body" {
    def Cube "Collider" (prepend apiSchemas = ["PhysicsCollisionAPI"]) {
        double size = 1
    }
}
""")
        scene = """#usda 1.0
(
    defaultPrim = "World"
    upAxis = "Z"
    metersPerUnit = 1
    kilogramsPerUnit = 1
)
def Xform "World" {
    def Xform "A" (references = @body.usda@</Body>
                   prepend apiSchemas = ["PhysicsRigidBodyAPI"]
                   instanceable = INSTANCEABLE) {}
    def Xform "B" (references = @body.usda@</Body>
                   prepend apiSchemas = ["PhysicsRigidBodyAPI"]
                   instanceable = INSTANCEABLE) {
        double3 xformOp:translate = (3, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
"""
        results = []
        for instanceable in ('false', 'true'):
            path = root / 'scene.usda'
            path.write_text(scene.replace('INSTANCEABLE', instanceable))
            masses = invoke([args.mass_props, path, '--overwrite', '--json'], args.timeout)
            bodies = {body['path']: body for body in json.loads(masses.stdout)['bodies']}
            compare({'/World/A', '/World/B'}, set(bodies), 'mass-property body paths')
            xml = root / (instanceable + '.xml')
            invoke([args.usd_to_mjcf, path, '-o', xml, '--model-name', 'instances', '--no-meshes'],
                   args.timeout)
            model = ET.parse(xml)
            if len(model.findall('.//worldbody//geom')) != 2:
                raise RuntimeError('MJCF export must contain both collision geometries')
            results.append((bodies, ET.tostring(model.getroot(), encoding='unicode')))
        compare(results[0][0], results[1][0], 'de-instanced vs instanced mass properties')
        if results[0][1] != results[1][1]:
            raise RuntimeError('de-instanced and instanced MJCF differ')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest='mode', required=True)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument('--timeout', type=float, default=120)
    common.add_argument('--jobs', type=int, default=2)
    common.add_argument('--limit', type=int)
    museum = modes.add_parser('museum', parents=[common], help='compare relationship and connection targets')
    museum.add_argument('--testenv', type=Path, required=True)
    museum.add_argument('--lusdcat', default='build_ninja/lusdcat')
    museum.add_argument('case', nargs='*', help='optional exact case names')
    facts = modes.add_parser('facts', parents=[common], help='compare applied schemas and composed physics facts')
    facts.add_argument('--simready-roots', type=Path)
    facts.add_argument('--test-composition', default='build_ninja/src/test_composition')
    facts.add_argument('--compare-compositor', action='store_true')
    facts.add_argument('fixtures', type=Path, nargs='*')
    joints = modes.add_parser('joints', parents=[common], help='compare per-layer joint diagnostics')
    joints.add_argument('--simready-layers', type=Path)
    joints.add_argument('--lusdchecker', default='build_ninja/lusdchecker')
    joints.add_argument('fixtures', type=Path, nargs='*')
    instances = modes.add_parser('instances', parents=[common], help='compare tools on two native instances')
    instances.add_argument('--mass-props', default='build_ninja/usd-mass-props')
    instances.add_argument('--usd-to-mjcf', default='build_ninja/usd-to-mjcf')
    args = parser.parse_args()
    if args.mode == 'instances':
        instance_case(args)
        print('Mass properties and MJCF agree on both instances.')
        return 0
    if not 1 <= args.jobs or (args.limit is not None and args.limit < 1):
        parser.error('--jobs and --limit must be positive')
    if args.mode == 'museum':
        paths = sorted(args.testenv.glob('testPcpMuseum_*.testenv/*/root.usda'))
        if args.case:
            missing = set(args.case) - {p.parent.name for p in paths}
            if missing:
                parser.error(f'unknown museum cases: {sorted(missing)}')
            paths = [p for p in paths if p.parent.name in args.case]
        check = museum_case
    elif args.mode == 'facts':
        paths = args.fixtures + (list(simready_roots(args.simready_roots)) if args.simready_roots else [])
        check = physics_facts
    else:
        paths = args.fixtures + (sorted(p for p in args.simready_layers.rglob('*')
                                        if p.is_file() and p.suffix.lower() in USD_SUFFIXES)
                                 if args.simready_layers else [])
        check = joint_case
    paths = sorted({path.resolve() for path in paths})[:args.limit]
    if not paths:
        parser.error('no fixtures found')

    def run(path):
        try:
            return check(path, args), None
        except (RuntimeError, ValueError, ImportError, OSError, subprocess.TimeoutExpired) as error:
            return None, str(error)

    failed = skipped = 0
    with ThreadPoolExecutor(max_workers=args.jobs) as workers:
        for path, (skip, error) in zip(paths, workers.map(run, paths)):
            if error:
                failed += 1
                print(f'FAIL {path}: {error}', flush=True)
            if skip:
                skipped += 1
                print(f'SKIP {path.parent.name}: {skip}', flush=True)
    print(f'{args.mode}: {len(paths) - skipped - failed} passed, {failed} failed, {skipped} skipped')
    return int(bool(failed) or len(paths) == skipped)


if __name__ == '__main__':
    sys.exit(main())
