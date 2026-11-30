import * as THREE from 'three';

/**
 * Create the common WebGL viewport used by the standalone demos. Scene
 * contents, camera conventions, lights, and render-loop policy remain with
 * each demo; this owns renderer defaults and responsive viewport sizing.
 */
export function createDemoRenderer(container, camera, {
  antialias = true,
  maxPixelRatio = 2,
  toneMapping = THREE.ACESFilmicToneMapping,
  exposure = 1,
  shadows = false,
  shadowType = THREE.PCFSoftShadowMap,
  colorSpace = THREE.SRGBColorSpace,
  alpha = false,
  canvas = null,
} = {}) {
  const renderer = new THREE.WebGLRenderer({ antialias, alpha, ...(canvas ? { canvas } : {}) });
  renderer.setPixelRatio(Math.min(window.devicePixelRatio || 1, maxPixelRatio));
  renderer.outputColorSpace = colorSpace;
  renderer.toneMapping = toneMapping;
  renderer.toneMappingExposure = exposure;
  renderer.shadowMap.enabled = shadows;
  renderer.shadowMap.type = shadowType;
  if (!canvas) container.appendChild(renderer.domElement);

  const resize = () => {
    const width = Math.max(1, Math.floor(container.clientWidth));
    const height = Math.max(1, Math.floor(container.clientHeight));
    renderer.setPixelRatio(Math.min(window.devicePixelRatio || 1, maxPixelRatio));
    camera.aspect = width / height;
    camera.updateProjectionMatrix();
    renderer.setSize(width, height, false);
  };
  const observer = new ResizeObserver(resize);
  observer.observe(container);
  window.addEventListener('resize', resize);
  resize();

  let disposed = false;
  return {
    renderer,
    resize,
    dispose() {
      if (disposed) return;
      disposed = true;
      observer.disconnect();
      window.removeEventListener('resize', resize);
      renderer.setAnimationLoop(null);
      renderer.dispose();
      renderer.domElement.remove();
    },
  };
}
