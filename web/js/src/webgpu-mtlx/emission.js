// SPDX-License-Identifier: Apache-2.0
/** Conservative proof only: unknown/custom/dynamic emission stays sampleable. */
export function mayEmit(document) {
  if (document.spectra?.emission_color) return true;
  const definitions = document.definitions || {};
  const nodes=new Map(document.nodes.map(n=>[n.name,n]));const visited=new Set();
  function port(p) {
    if(!p||p.value==='')return false;
    if(!p.nodename||p.nodegraph||p.interfacename)return true;
    return node(nodes.get(p.nodename));
  }
  function node(n) {
    if (!n || visited.has(n.name)) return true;
    visited.add(n.name);
    // Match the graph compiler's direct NodeDef path. Inheritance,
    // implicit selection and node graphs remain conservatively emissive.
    const definition = n.nodedef && Object.hasOwn(definitions, n.nodedef) ? definitions[n.nodedef] : null;
    if (n.nodedef && (!definition || definition.inherit ||
      Object.values(document.graphs || {}).some(graph => graph.nodedef === definition.name))) return true;
    if (!n.nodedef && Object.keys(definitions).length) return true;
    const inputs = {...definition?.inputs, ...n.inputs};
    if(n.category==='surfacematerial')return port(inputs.surfaceshader);
    if(n.category==='surface')return port(inputs.edf);
    if(['standard_surface','open_pbr_surface'].includes(n.category)) {
      const p=inputs[n.category==='standard_surface'?'emission':'emission_luminance'];
      return !!p && (!!p.nodename||!!p.nodegraph||!!p.interfacename||!!p.defaultgeomprop||Number(p.value)!==0);
    }
    return true;
  }
  return document.output?port(document.output):node(document.nodes.at(-1));
}
