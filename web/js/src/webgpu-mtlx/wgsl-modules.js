// SPDX-License-Identifier: Apache-2.0
// Select the functions reachable from one WGSL entry point. Keeping declarations
// intact lets each GPU pipeline validate a smaller, independent module without
// maintaining separate hand-written copies of the shared scene ABI.
function skipTrivia(source, index) {
  while (index < source.length) {
    if (/\s/.test(source[index])) { index++; continue; }
    if (source.startsWith('//', index)) {
      const end = source.indexOf('\n', index + 2);
      index = end < 0 ? source.length : end + 1;
      continue;
    }
    if (source.startsWith('/*', index)) {
      const end = source.indexOf('*/', index + 2);
      if (end < 0) throw new Error('Unterminated WGSL block comment');
      index = end + 2;
      continue;
    }
    break;
  }
  return index;
}

function findBodyEnd(source, open) {
  let depth = 0;
  for (let i = open; i < source.length; i++) {
    if (source.startsWith('//', i)) {
      const end = source.indexOf('\n', i + 2);
      i = end < 0 ? source.length : end;
      continue;
    }
    if (source.startsWith('/*', i)) {
      const end = source.indexOf('*/', i + 2);
      if (end < 0) throw new Error('Unterminated WGSL block comment');
      i = end + 1;
      continue;
    }
    if (source[i] === '{') depth++;
    else if (source[i] === '}' && --depth === 0) return i + 1;
  }
  throw new Error('Unterminated WGSL function body');
}

function functionsIn(source) {
  const functions = [];
  const visible = source.split('');
  for (let i = 0; i < source.length; i++) {
    if (source.startsWith('//', i)) {
      const end = source.indexOf('\n', i + 2);
      const stop = end < 0 ? source.length : end;
      for (let j = i; j < stop; j++) visible[j] = ' ';
      i = stop - 1;
    } else if (source.startsWith('/*', i)) {
      const end = source.indexOf('*/', i + 2);
      if (end < 0) throw new Error('Unterminated WGSL block comment');
      for (let j = i; j < end + 2; j++) visible[j] = ' ';
      i = end + 1;
    }
  }
  const pattern = /\bfn\s+([A-Za-z_]\w*)\s*\(/g;
  const searchable = visible.join('');
  for (let match; (match = pattern.exec(searchable));) {
    const name = match[1];
    const previousFunctionEnd = functions.at(-1)?.end ?? 0;
    const lineStart = source.lastIndexOf('\n', match.index - 1) + 1;
    let start = Math.max(lineStart, previousFunctionEnd);
    // Generated declarations may share a line. Include attributes, but
    // preserve any preceding declaration on that same line.
    const prefix = searchable.slice(start, match.index);
    const attributes = /(?:@[A-Za-z_]\w*(?:\([^;{}\n]*?\))?\s*)+$/.exec(prefix);
    start = attributes ? start + attributes.index : match.index;
    // Include WGSL attributes that may be placed on preceding lines.
    if (!searchable.slice(lineStart, start).trim()) start = lineStart;
    while (start > previousFunctionEnd && source[start - 1] === '\n') {
      const previousEnd = source.lastIndexOf('\n', start - 1);
      if (previousEnd < previousFunctionEnd) break;
      const previousStart = source.lastIndexOf('\n', previousEnd - 1) + 1;
      const previous = source.slice(previousStart, previousEnd).trim();
      // Only function attributes belong to the function. Resource declarations
      // also start with @group/@binding, so requiring an attribute-only line
      // prevents a function range from swallowing preceding module globals.
      if (!/^(?:@[A-Za-z_]\w*(?:\([^;{}\n]*?\))?\s*)+$/.test(previous)) break;
      start = previousStart;
    }
    let open = skipTrivia(source, pattern.lastIndex);
    while (open < source.length && searchable[open] !== '{') open++;
    if (open === source.length) throw new Error(`WGSL function ${name} has no body`);
    const end = findBodyEnd(source, open);
    functions.push({ name, start, end, body: source.slice(match.index, end) });
    pattern.lastIndex = end;
  }
  return functions;
}

function moduleFromFunctions(source, functions, byName, entryPoint) {
  if (!byName.has(entryPoint)) throw new Error(`WGSL entry point not found: ${entryPoint}`);
  const reachable = new Set();
  const pending = [entryPoint];
  while (pending.length) {
    const name = pending.pop();
    if (reachable.has(name)) continue;
    const fn = byName.get(name);
    if (!fn) continue;
    reachable.add(name);
    const calls = fn.body.matchAll(/\b([A-Za-z_]\w*)\s*\(/g);
    for (const call of calls) if (byName.has(call[1]) && !reachable.has(call[1])) pending.push(call[1]);
  }
  let result = '';
  let cursor = 0;
  for (const fn of functions) {
    result += source.slice(cursor, fn.start);
    if (reachable.has(fn.name)) result += source.slice(fn.start, fn.end);
    cursor = fn.end;
  }
  return result + source.slice(cursor);
}

export function wgslModulesForEntryPoints(source, entryPoints) {
  if (typeof source !== 'string' || !Array.isArray(entryPoints) || entryPoints.some(name => typeof name !== 'string' || !name)) throw new TypeError('WGSL source and entry points are required');
  const functions = functionsIn(source);
  const byName = new Map(functions.map(fn => [fn.name, fn]));
  return Object.fromEntries(entryPoints.map(name => [name, moduleFromFunctions(source, functions, byName, name)]));
}

export function wgslModuleForEntryPoint(source, entryPoint) {
  return wgslModulesForEntryPoints(source, [entryPoint])[entryPoint];
}
