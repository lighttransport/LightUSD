// Only use audits tied to every source revision in the catalog. A stale audit
// must never silently expose unverified entries after a catalog update.
export function verifiedStages(catalog, audit) {
  if (!catalog.sources.every(source => audit.sources.some(
    item => item.id === source.id && item.revision === source.revision))) return [];
  const keys = new Set(audit.stages.map(item => `${item.source}\0${item.path}`));
  return catalog.stages.filter(item => keys.has(`${item.source}\0${item.path}`));
}
