// SPDX-License-Identifier: Apache-2.0
// Core Layer JSON only adds fields to the format it shares with the legacy
// module. legacyFields() drops exactly those additions, so that the rest can be
// compared for equality; core's own round trip of the additions is tested in
// tests/core/test_layer_json.cc.
const DICTIONARIES = ['customLayerData', 'expressionVariables', 'customData',
  'assetInfo', 'sdrMetadata'];

function dropTypeHints(record) {
  for (const name of DICTIONARIES)
    if (record && Object.hasOwn(record, name)) delete record[`${name}Types`];
}

export function legacyFields(document) {
  const json = structuredClone(document);
  dropTypeHints(json.metas);
  const pending = Object.values(json.primSpecs || {});
  while (pending.length) {
    const prim = pending.pop();
    delete prim.metas;
    delete prim.variantSetOptions;
    for (const operation of prim.references || [])
      for (const item of operation.items) dropTypeHints(item);
    for (const property of Object.values(prim.properties || {})) {
      const {attribute, relationship} = property;
      if (property.propertyType === 'emptyAttribute')
        for (const name of ['variability', 'metadata', 'spline']) delete property[name];
      if (relationship)
        for (const name of ['listEdits', 'metadata', 'default', 'variability'])
          delete relationship[name];
      if (attribute) {
        for (const name of ['connectionEdits', 'connectionBlocked', 'spline'])
          delete attribute[name];
        dropTypeHints(attribute.metadata);
      }
    }
    pending.push(...Object.values(prim.children || {}));
  }
  return json;
}
