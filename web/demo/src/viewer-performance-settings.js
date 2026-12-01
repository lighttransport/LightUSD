export const DEFAULT_PEAK_RSS_TARGET_MIB = 640;
export const PEAK_RSS_TARGET_STORAGE_KEY = 'lightusd.viewer.peakRssTargetMiB';
export const LOW_MEMORY_MODE_STORAGE_KEY = 'lightusd.viewer.lowMemoryMode';
export const PLAY_ALL_CLIPS_STORAGE_KEY = 'lightusd.viewer.playAllClips';

export function normalizePeakRssTargetMiB(value) {
  if (value === '' || value === null || value === undefined) {
    return DEFAULT_PEAK_RSS_TARGET_MIB;
  }
  const numeric = Number(value);
  if (!Number.isFinite(numeric)) return DEFAULT_PEAK_RSS_TARGET_MIB;
  return Math.max(64, Math.min(16384, Math.round(numeric)));
}

export function viewerMemoryProcessingOptions(lowMemoryMode = true) {
  const enabled = lowMemoryMode !== false;
  return {
    deferPackageMedia: enabled,
    streamRootLayer: enabled,
    compactNodeMatrices: enabled,
    omitNodeWorldMatrices: enabled,
  };
}
