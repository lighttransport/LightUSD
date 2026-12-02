import {hasImageBytes,createDecodedImageTexture} from './CoreImageTexture.js';
import {textureDataCacheKey as textureCacheKey} from './TextureCacheKeys.js';
import * as THREE from 'three';
import { decodeEXR as decodeEXRWithFallback } from './EXRDecoder.js';

/**
 * LightUSD MaterialX / OpenPBR Material Utilities
 *
 * This module provides utilities for converting MaterialX OpenPBR materials
 * from USD files to Three.js MeshPhysicalMaterial.
 *
 * Key features:
 * - OpenPBR parameter extraction from JSON format (flat and grouped)
 * - Texture loading from USD scene with caching (including EXR/HDR)
 * - Full OpenPBR to MeshPhysicalMaterial conversion
 * - Support for all OpenPBR layers: base, specular, transmission, subsurface,
 *   coat, sheen, fuzz, thin_film, emission, geometry
 */

// Reference to LightUSD WASM module for HDR/EXR decoding
let _lightusd = null;

/**
 * Set LightUSD WASM module for texture decoding
 * @param {Object} lightusd - LightUSD WASM module
 */
export function setLightUSD(lightusd) {
    _lightusd = lightusd;
}

// ============================================================================
// OpenPBR Parameter Mapping to Three.js MeshPhysicalMaterial
// ============================================================================

/**
 * Mapping from OpenPBR parameter names to Three.js material properties
 */
const OPENPBR_TO_THREEJS_MAP = {
    // Base layer
    'base_color': { property: 'color', type: 'color' },
    'base_weight': { property: null, type: 'scalar' }, // Not directly mapped
    'base_metalness': { property: 'metalness', type: 'scalar' },
    'base_roughness': { property: null, type: 'scalar' }, // Use specular_roughness instead
    'base_diffuse_roughness': { property: null, type: 'scalar' }, // Oren-Nayar, not in Three.js

    // Specular layer
    'specular_weight': { property: null, type: 'scalar' },
    'specular_color': { property: 'specularColor', type: 'color' },
    'specular_roughness': { property: 'roughness', type: 'scalar' },
    'specular_ior': { property: 'ior', type: 'scalar' },
    'specular_ior_level': { property: null, type: 'scalar' },
    'specular_anisotropy': { property: 'anisotropy', type: 'scalar' },
    'specular_rotation': { property: 'anisotropyRotation', type: 'scalar' },

    // Transmission
    'transmission_weight': { property: 'transmission', type: 'scalar' },
    'transmission_color': { property: 'attenuationColor', type: 'color' },
    'transmission_depth': { property: 'attenuationDistance', type: 'scalar' },

    // Subsurface
    'subsurface_weight': { property: null, type: 'scalar' }, // Complex SSS not in Three.js
    'subsurface_color': { property: null, type: 'color' },
    'subsurface_radius': { property: null, type: 'color' },
    'subsurface_scale': { property: null, type: 'scalar' },

    // Coat (clearcoat)
    'coat_weight': { property: 'clearcoat', type: 'scalar' },
    'coat_color': { property: null, type: 'color' }, // Not directly supported
    'coat_roughness': { property: 'clearcoatRoughness', type: 'scalar' },
    'coat_ior': { property: null, type: 'scalar' },

    // Sheen
    'sheen_weight': { property: 'sheen', type: 'scalar' },
    'sheen_color': { property: 'sheenColor', type: 'color' },
    'sheen_roughness': { property: 'sheenRoughness', type: 'scalar' },

    // Fuzz (similar to sheen in Three.js)
    'fuzz_weight': { property: 'sheen', type: 'scalar' },
    'fuzz_color': { property: 'sheenColor', type: 'color' },
    'fuzz_roughness': { property: 'sheenRoughness', type: 'scalar' },

    // Thin film (iridescence)
    'thin_film_weight': { property: 'iridescence', type: 'scalar' },
    'thin_film_thickness': { property: 'iridescenceThicknessRange', type: 'scalar' },
    'thin_film_ior': { property: 'iridescenceIOR', type: 'scalar' },

    // Emission
    'emission_color': { property: 'emissive', type: 'color' },
    'emission_luminance': { property: 'emissiveIntensity', type: 'scalar' },

    // Geometry
    'opacity': { property: 'opacity', type: 'scalar' },
    'geometry_opacity': { property: 'opacity', type: 'scalar' },
    'normal': { property: null, type: 'normal' },
    'geometry_normal': { property: null, type: 'normal' },
};

/**
 * Mapping from OpenPBR parameters to Three.js texture map names
 */
const OPENPBR_TEXTURE_MAP = {
    'base_color': 'map',
    'base_metalness': 'metalnessMap',
    'specular_roughness': 'roughnessMap',
    'specular_color': 'specularColorMap',
    'normal': 'normalMap',
    'geometry_normal': 'normalMap',
    'emission_color': 'emissiveMap',
    'opacity': 'alphaMap',
    'geometry_opacity': 'alphaMap',
    'coat_roughness': 'clearcoatRoughnessMap',
    'coat_normal': 'clearcoatNormalMap',
    'sheen_color': 'sheenColorMap',
    'sheen_roughness': 'sheenRoughnessMap',
    'thin_film_thickness': 'iridescenceThicknessMap',
};

// ============================================================================
// Helper Functions
// ============================================================================

/**
 * Extract scalar or color value from OpenPBR parameter
 * Handles both direct values and {type, value} wrapper format
 */
function extractValue(param) {
    if (param === undefined || param === null) return undefined;
    if (typeof param === 'number') return param;
    if (Array.isArray(param)) return param;
    if (typeof param === 'object') {
        if (param.value !== undefined) return param.value;
        if (param.type === 'value') return param.value;
    }
    return param;
}

function extractScalar(param) {
    const value = extractValue(param);
    const scalar = Array.isArray(value) ? value[0] : value;
    return Number.isFinite(scalar) ? scalar : undefined;
}

// OpenPBR specifies micrometers. Three.js uses nanometers for iridescence.
function applyOpenPBRThinFilm(material, getParam) {
    material.iridescence = extractScalar(getParam('thin_film_weight')) ?? 0;
    const thicknessNm = (extractScalar(getParam('thin_film_thickness')) ?? 0.5) * 1000;
    material.iridescenceThicknessRange = [thicknessNm, thicknessNm];
    material.iridescenceIOR = extractScalar(getParam('thin_film_ior')) ?? 1.4;
}

/**
 * Check if parameter has a texture
 */
function hasTexture(param) {
    if (!param || typeof param !== 'object') return false;
    return param.textureId !== undefined && param.textureId >= 0;
}

/**
 * Get texture ID from parameter
 */
function getTextureId(param) {
    if (!hasTexture(param)) return -1;
    return param.textureId;
}

/**
 * Create THREE.Color from RGB array with optional color space handling
 */
function createColor(rgb, colorSpace = 'srgb', usdScene = null) {
    if (!rgb || !Array.isArray(rgb)) return new THREE.Color(1, 1, 1);
    const metadata = usdScene && typeof usdScene.getSceneMetadata === 'function'
        ? usdScene.getSceneMetadata() : null;
    const m = metadata?.workingToDisplayLinear;
    const converted = m && m.length === 9
        ? [m[0] * rgb[0] + m[1] * rgb[1] + m[2] * rgb[2],
            m[3] * rgb[0] + m[4] * rgb[1] + m[5] * rgb[2],
            m[6] * rgb[0] + m[7] * rgb[1] + m[8] * rgb[2]]
        : rgb;
    const color = new THREE.Color(converted[0], converted[1], converted[2]);
    return color;
}

/**
 * Extract normal map strength (`normal_map_scale`) from OpenPBR geometry data.
 */
function extractNormalMapScale(geometryData) {
    if (!geometryData || typeof geometryData !== 'object') return 1.0;
    const scale = extractValue(geometryData.normal_map_scale);
    return (typeof scale === 'number' && Number.isFinite(scale)) ? scale : 1.0;
}

/**
 * Resolve normal parameter (`normal` or `geometry_normal`) from OpenPBR geometry data.
 */
function extractNormalParam(geometryData) {
    if (!geometryData || typeof geometryData !== 'object') return undefined;
    return geometryData.normal !== undefined ? geometryData.normal : geometryData.geometry_normal;
}

/**
 * Apply normal map strength to Three.js material.
 */
function applyNormalScale(material, normalScale) {
    const scale = (typeof normalScale === 'number' && Number.isFinite(normalScale)) ? normalScale : 1.0;
    material.normalScale = new THREE.Vector2(scale, scale);
}

/**
 * Apply normal map texture in async (await) conversion path.
 */
async function applyNormalMapLoaded(material, normalParam, normalScale, usdScene, textureCache, textureManager = null, skipTextures = false) {
    if (skipTextures || !(normalParam !== undefined && usdScene && hasTexture(normalParam))) {
        return;
    }

    const textureId = getTextureId(normalParam);
    applyNormalScale(material, normalScale);

    if (textureManager) {
        textureManager.queueTexture(material, 'normalMap', textureId, usdScene, {
            normalScale
        });
        return;
    }

    const texture = await loadTextureFromUSD(usdScene, textureId, textureCache);
    if (texture) {
        material.normalMap = texture;
        material.userData.textures.normalMap = { textureId, texture };
        material.needsUpdate = true;
    }
}

/**
 * Extract normal map strength (`normal_map_scale`) from grouped getter access.
 */
function extractNormalMapScaleFromGetter(getParam) {
    if (typeof getParam !== 'function') return 1.0;
    const scale = extractValue(getParam('normal_map_scale', 'geometry'));
    return (typeof scale === 'number' && Number.isFinite(scale)) ? scale : 1.0;
}

/**
 * Resolve normal parameter (`normal` or `geometry_normal`) from grouped getter access.
 */
function extractNormalParamFromGetter(getParam) {
    if (typeof getParam !== 'function') return undefined;
    return getParam('normal', 'geometry') ?? getParam('geometry_normal', 'geometry');
}

/**
 * Apply OpenPBR normal map using grouped getter access.
 * `loadTextureFn` can be overridden by callers that own custom texture loading behavior.
 */
async function applyOpenPBRNormalMapFromGetter(
    material,
    getParam,
    usdScene,
    textureCache = null,
    loadTextureFn = loadTextureFromUSD
) {
    const normalParam = extractNormalParamFromGetter(getParam);
    if (loadTextureFn === null || !(normalParam !== undefined && usdScene && hasTexture(normalParam))) {
        return;
    }

    const textureId = getTextureId(normalParam);
    const texture = await loadTextureFn(usdScene, textureId, textureCache);
    if (texture) {
        const normalScale = extractNormalMapScaleFromGetter(getParam);
        material.normalMap = texture;
        applyNormalScale(material, normalScale);
        material.userData.textures.normalMap = { textureId, texture };
    }
}

/**
 * Detect MIME type from image data
 */
function getMimeType(imgData) {
    if (imgData.uri) {
        const ext = imgData.uri.split('.').pop().toLowerCase().split('?')[0];
        const mimeTypes = {
            'png': 'image/png',
            'jpg': 'image/jpeg',
            'jpeg': 'image/jpeg',
            'webp': 'image/webp',
            'gif': 'image/gif',
            'exr': 'image/x-exr',
            'hdr': 'image/vnd.radiance'
        };
        if (mimeTypes[ext]) return mimeTypes[ext];
    }

    // Check magic bytes
    if (imgData.data && imgData.data.length >= 4) {
        const data = new Uint8Array(imgData.data);
        // PNG magic: 0x89 0x50 0x4E 0x47
        if (data[0] === 0x89 && data[1] === 0x50 && data[2] === 0x4E && data[3] === 0x47) return 'image/png';
        // JPEG magic: 0xFF 0xD8 0xFF
        if (data[0] === 0xFF && data[1] === 0xD8 && data[2] === 0xFF) return 'image/jpeg';
        // WEBP magic: RIFF....WEBP
        if (data[0] === 0x52 && data[1] === 0x49 && data[2] === 0x46 && data[3] === 0x46) return 'image/webp';
        // EXR magic: 0x76 0x2F 0x31 0x01
        if (data[0] === 0x76 && data[1] === 0x2F && data[2] === 0x31 && data[3] === 0x01) return 'image/x-exr';
        // HDR magic: "#?" (Radiance format)
        if (data[0] === 0x23 && data[1] === 0x3F) return 'image/vnd.radiance';
    }

    return 'image/png';
}

/**
 * Check if MIME type is HDR format (EXR or HDR)
 */
function isHDRFormat(mimeType) {
    return mimeType === 'image/x-exr' || mimeType === 'image/vnd.radiance';
}

/**
 * Decode HDR/EXR texture data and create Three.js DataTexture
 * @param {Uint8Array|ArrayBuffer} data - Image data
 * @param {string} mimeType - MIME type
 * @returns {THREE.DataTexture|null}
 */
async function decodeHDRTexture(data, mimeType) {
    const buffer = data instanceof ArrayBuffer ? data : data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);

    if (mimeType === 'image/x-exr') {
        const exr = _lightusd?.loadFeature ? await _lightusd.loadFeature('exr') : _lightusd;
        // Use EXR decoder with LightUSD fallback
        const result = decodeEXRWithFallback(buffer, exr, {
            outputFormat: 'float16',
            preferThreeJS: true,
        });

        if (result.success) {
            const texture = new THREE.DataTexture(
                result.data,
                result.width,
                result.height,
                THREE.RGBAFormat,
                result.format === 'float16' ? THREE.HalfFloatType : THREE.FloatType
            );
            texture.minFilter = THREE.LinearFilter;
            texture.magFilter = THREE.LinearFilter;
            texture.generateMipmaps = false;
            texture.flipY = true;
            texture.needsUpdate = true;
            return texture;
        }
    } else if (mimeType === 'image/vnd.radiance') {
        // Use LightUSD HDR decoder (faster)
        if (_lightusd && typeof _lightusd.decodeHDR === 'function') {
            const uint8Array = data instanceof Uint8Array ? data : new Uint8Array(buffer);
            const result = _lightusd.decodeHDR(uint8Array, 'float16');

            if (result.success) {
                const texture = new THREE.DataTexture(
                    result.data,
                    result.width,
                    result.height,
                    THREE.RGBAFormat,
                    THREE.HalfFloatType
                );
                texture.minFilter = THREE.LinearFilter;
                texture.magFilter = THREE.LinearFilter;
                texture.generateMipmaps = false;
                texture.flipY = true;
                texture.needsUpdate = true;
                return texture;
            }
        }
    }

    return null;
}

// ============================================================================
// Texture Loading
// ============================================================================

const UNSUPPORTED_BROWSER_TEXTURE_EXTENSIONS = new Set([
    'psd', 'psb', 'tif', 'tiff', 'tx', 'tex', 'ies'
]);

function getTextureExtension(uri = '') {
    const clean = String(uri).split(/[?#]/, 1)[0].replace(/@$/, '');
    const match = /\.([A-Za-z0-9]+)$/.exec(clean);
    return match ? match[1].toLowerCase() : '';
}

function isUnsupportedBrowserTextureURI(uri = '') {
    return UNSUPPORTED_BROWSER_TEXTURE_EXTENSIONS.has(getTextureExtension(uri));
}

function warnUnsupportedTexture(textureId, uri, reason = '') {
    console.warn(`Unsupported texture format for texture ${textureId}; skipping texture load`, {
        textureId,
        uri: uri || '',
        extension: getTextureExtension(uri),
        reason
    });
}

function threeWrapMode(wrap) {
    switch (String(wrap || '').toLowerCase()) {
        case 'repeat':
        case 'tile':
        case 'tileforever':
            return THREE.RepeatWrapping;
        case 'mirror':
        case 'mirroredrepeat':
            return THREE.MirroredRepeatWrapping;
        case 'clamp_to_edge':
        case 'clamp':
        case 'black':
        case 'clamp_to_border':
        default:
            return THREE.ClampToEdgeWrapping;
    }
}

function applyTextureSampler(texture, texData = null) {
    if (!texture || !texData) return texture;

    texture.wrapS = threeWrapMode(texData.wrapS);
    texture.wrapT = threeWrapMode(texData.wrapT);

    if (texData.hasTransform2d) {
        const scaleU = Number.isFinite(texData.txScaleU) ? texData.txScaleU : 1;
        const scaleV = Number.isFinite(texData.txScaleV) ? texData.txScaleV : 1;
        const translateU = Number.isFinite(texData.txTranslationU) ? texData.txTranslationU : 0;
        const translateV = Number.isFinite(texData.txTranslationV) ? texData.txTranslationV : 0;
        const rotation = Number.isFinite(texData.txRotation) ? texData.txRotation : 0;
        texture.repeat.set(scaleU, scaleV);
        texture.offset.set(translateU, translateV);
        texture.rotation = rotation;
        texture.center.set(0, 0);
        texture.matrixAutoUpdate = true;
    }

    texture.needsUpdate = true;
    return texture;
}

/**
 * Load texture from USD scene
 * @param {Object} usdScene - USD scene object with getTexture/getImage methods
 * @param {number} textureId - Texture ID
 * @param {Map} cache - Optional texture cache
 * @returns {Promise<THREE.Texture|null>}
 */
async function loadTextureFromUSD(usdScene, textureId, cache = null) {
    if (textureId === undefined || textureId < 0) return null;

    try {
        const texData = usdScene.getTexture(textureId);
        if (!texData || texData.textureImageId === undefined || texData.textureImageId < 0) {
            console.warn(`Texture ${textureId} has no valid image data`);
            return null;
        }

        const cacheKey = textureCacheKey(textureId, texData);
        if (cache && cache.has(cacheKey)) {
            return cache.get(cacheKey);
        }

        const imgData = usdScene.getImageCopy(texData.textureImageId);
        if (!imgData) {
            console.warn(`Image ${texData.textureImageId} not found`);
            return null;
        }
        const imageURI = imgData.uri || '';
        if (!imgData.decoded && isUnsupportedBrowserTextureURI(imageURI)) {
            warnUnsupportedTexture(textureId, imageURI, 'browser TextureLoader cannot decode this source format');
            return null;
        }

        let texture = null;

        // Case 1: URI only - try to find embedded alternative first
        if (imgData.uri && !hasImageBytes(imgData)) {
            // LightUSD may create duplicate image entries: one with URI reference (bufferId=-1)
            // and one with embedded data (bufferId>=0). Try to find the embedded version.
            const filename = imageURI.replace(/^\.\//, ''); // Remove leading ./
            let foundEmbedded = false;

            if (typeof usdScene.numImages === 'function') {
                const numImages = usdScene.numImages();
                for (let i = 0; i < numImages; i++) {
                    const altImg = usdScene.getImageCopy(i);
                    if (hasImageBytes(altImg) && altImg.uri === filename) {
                        if (!altImg.decoded && isUnsupportedBrowserTextureURI(altImg.uri || filename)) {
                            warnUnsupportedTexture(textureId, altImg.uri || filename, 'embedded image keeps an unsupported source format');
                            return null;
                        }
                        // Found embedded version - use it instead
                        const altImgData = altImg;
                        if (altImgData.data) {
                            if (altImgData.decoded) {
                                texture = createDecodedImageTexture(altImgData);
                            } else {
                                const mimeType = getMimeType(altImgData);
                                // Check if HDR format - use specialized decoder
                                if (isHDRFormat(mimeType)) {
                                    texture = await decodeHDRTexture(altImgData.data, mimeType);
                                } else {
                                    const blob = new Blob([altImgData.data], { type: mimeType });
                                    const blobUrl = URL.createObjectURL(blob);
                                    try {
                                        const loader = new THREE.TextureLoader();
                                        texture = await loader.loadAsync(blobUrl);
                                    } finally {
                                        URL.revokeObjectURL(blobUrl);
                                    }
                                }
                            }
                            foundEmbedded = true;
                            break;
                        }
                    }
                }
            }

            // Fall back to loading from URI if no embedded version found
            if (!foundEmbedded) {
                const loader = new THREE.TextureLoader();
                texture = await loader.loadAsync(imageURI);
            }
        }
        // Case 2 & 3: Embedded texture
        else if (hasImageBytes(imgData)) {
            if (imgData.decoded) {
                // Already decoded - create DataTexture
                texture = createDecodedImageTexture(imgData);
            } else {
                // Needs decoding - check format and decode
                const mimeType = getMimeType(imgData);

                // Check if HDR format - use specialized decoder
                if (isHDRFormat(mimeType)) {
                    texture = await decodeHDRTexture(imgData.data, mimeType);
                } else {
                    // Standard image - use Blob and TextureLoader
                    const blob = new Blob([imgData.data], { type: mimeType });
                    const blobUrl = URL.createObjectURL(blob);
                    try {
                        const loader = new THREE.TextureLoader();
                        texture = await loader.loadAsync(blobUrl);
                    } finally {
                        URL.revokeObjectURL(blobUrl);
                    }
                }
            }
        }

        texture = applyTextureSampler(texture, texData);

        if (texture && cache) {
            cache.set(cacheKey, texture);
        }

        return texture;

    } catch (error) {
        console.warn(`Failed to load texture ${textureId}; skipping texture`, {
            textureId,
            error,
            expectedForUnsupportedFormats: true
        });
        return null;
    }
}

// ============================================================================
// OpenPBR to MeshPhysicalMaterial Conversion
// ============================================================================

/**
 * Convert OpenPBR material data to Three.js MeshPhysicalMaterial
 * Waits for all textures to load before returning the material.
 *
 * @param {Object} materialData - OpenPBR material data from USD
 * @param {Object} usdScene - USD scene for texture loading
 * @param {Object} options - Conversion options
 * @returns {Promise<THREE.MeshPhysicalMaterial>}
 */
async function convertOpenPBRToMeshPhysicalMaterialLoaded(materialData, usdScene = null, options = {}) {
    const material = new THREE.MeshPhysicalMaterial();

    // Store texture references for later management
    material.userData.textures = {};
    material.userData.materialType = 'OpenPBR';
    material.userData.openPBRData = materialData;

    // Get OpenPBR data - support multiple formats
    let pbr = null;

    // Check for grouped format first
    if (materialData.openPBR) {
        pbr = materialData.openPBR;
        material.userData.format = 'grouped';
    }
    // Check for flat format
    else if (materialData.base_color !== undefined ||
             materialData.base_metalness !== undefined ||
             materialData.specular_roughness !== undefined) {
        pbr = { flat: materialData };
        material.userData.format = 'flat';
    }
    // Check for openPBRShader format
    else if (materialData.openPBRShader) {
        pbr = { flat: materialData.openPBRShader };
        material.userData.format = 'flat';
    }

    if (!pbr) {
        console.warn('No OpenPBR data found in material');
        return material;
    }

	    // Texture cache and delayed loading manager
	    const textureCache = options.textureCache || new Map();
	    const textureManager = options.textureLoadingManager || null;
	    const skipTextures = options.skipTextures || false;

    // Helper to apply parameter with optional texture
    const applyParam = async (paramName, paramValue, group = null) => {
        const mapping = OPENPBR_TO_THREEJS_MAP[paramName];
        if (!mapping || !mapping.property) return;

        const value = mapping.type === 'scalar' ? extractScalar(paramValue) : extractValue(paramValue);

        // Apply scalar or color value
        if (mapping.type === 'color' && Array.isArray(value)) {
            material[mapping.property] = createColor(value, 'linear', usdScene);
        } else if (mapping.type === 'scalar' && typeof value === 'number') {
            material[mapping.property] = value;
        }

        // Load and apply texture if present
	        if (!skipTextures && usdScene && hasTexture(paramValue)) {
            const texMapName = OPENPBR_TEXTURE_MAP[paramName];
            if (texMapName) {
                const textureId = getTextureId(paramValue);
                if (mapping.type === 'color') material[mapping.property].setRGB(1, 1, 1);
                if (mapping.type === 'scalar') material[mapping.property] = 1;

                // If textureLoadingManager is provided, queue texture for later loading
                if (textureManager) {
                    textureManager.queueTexture(material, texMapName, textureId, usdScene);
                } else {
                    // Load immediately (original behavior)
                    const texture = await loadTextureFromUSD(usdScene, textureId, textureCache);
                    if (texture) {
                        material[texMapName] = texture;
                        material.userData.textures[texMapName] = {
                            textureId: textureId,
                            texture: texture
                        };
                        material.needsUpdate = true;
                    }
                }
            }
        }
    };

    // Process flat format
    if (pbr.flat) {
        const flat = pbr.flat;

        // Base layer
        await applyParam('base_color', flat.base_color);
        await applyParam('base_metalness', flat.base_metalness);

        // Specular layer
        await applyParam('specular_roughness', flat.specular_roughness);
        await applyParam('specular_ior', flat.specular_ior);
        await applyParam('specular_color', flat.specular_color);
        await applyParam('specular_anisotropy', flat.specular_anisotropy);

        // Transmission
        await applyParam('transmission_weight', flat.transmission_weight);
        await applyParam('transmission_color', flat.transmission_color);

        // Coat
        await applyParam('coat_weight', flat.coat_weight);
        await applyParam('coat_roughness', flat.coat_roughness);

        // Sheen/Fuzz
        if (flat.sheen_weight !== undefined) {
            await applyParam('sheen_weight', flat.sheen_weight);
            await applyParam('sheen_color', flat.sheen_color);
            await applyParam('sheen_roughness', flat.sheen_roughness);
        } else if (flat.fuzz_weight !== undefined) {
            await applyParam('fuzz_weight', flat.fuzz_weight);
            await applyParam('fuzz_color', flat.fuzz_color);
            await applyParam('fuzz_roughness', flat.fuzz_roughness);
        }

        // Thin film (iridescence)
        applyOpenPBRThinFilm(material, name => flat[name]);

        // Emission
        if (flat.emission_color !== undefined) {
            const emissionColor = extractValue(flat.emission_color);
            if (emissionColor && Array.isArray(emissionColor)) {
                material.emissive = createColor(emissionColor, 'linear', usdScene);
            }
            // Load emission texture
            if (!skipTextures && usdScene && hasTexture(flat.emission_color)) {
                material.emissive.setRGB(1, 1, 1);
                const textureId = getTextureId(flat.emission_color);
                if (textureManager) {
                    textureManager.queueTexture(material, 'emissiveMap', textureId, usdScene);
                } else {
                    const texture = await loadTextureFromUSD(usdScene, textureId, textureCache);
                    if (texture) {
                        material.emissiveMap = texture;
                        material.userData.textures.emissiveMap = { textureId, texture };
                    }
                }
            }
        }
        if (flat.emission_luminance !== undefined) {
            material.emissiveIntensity = extractScalar(flat.emission_luminance) ?? 0;
        }

        // Geometry - opacity/alpha
        const opacityParam = flat.opacity !== undefined ? flat.opacity : flat.geometry_opacity;
        if (opacityParam !== undefined) {
            const opacityValue = extractScalar(opacityParam);
            if (typeof opacityValue === 'number') {
                material.opacity = opacityValue;
                material.transparent = opacityValue < 1.0;
            }
            if (!skipTextures && usdScene && hasTexture(opacityParam)) {
                const textureId = getTextureId(opacityParam);
                // For alpha maps, we need to set transparent=true even in delayed mode
                material.transparent = true;
                if (textureManager) {
                    textureManager.queueTexture(material, 'alphaMap', textureId, usdScene);
                } else {
                    const texture = await loadTextureFromUSD(usdScene, textureId, textureCache);
                    if (texture) {
                        material.alphaMap = texture;
                        material.userData.textures.alphaMap = { textureId, texture };
                    }
                }
            }
        }

        const normalParam = extractNormalParam(flat);
        const normalScale = extractNormalMapScale(flat);
        await applyNormalMapLoaded(material, normalParam, normalScale, usdScene, textureCache, textureManager, skipTextures);
    }

    // Process grouped format
    else {
        // Base layer
        if (pbr.base) {
            await applyParam('base_color', pbr.base.base_color);
            await applyParam('base_metalness', pbr.base.base_metalness);
        }

        // Specular layer
        if (pbr.specular) {
            await applyParam('specular_roughness', pbr.specular.specular_roughness);
            await applyParam('specular_ior', pbr.specular.specular_ior);
            await applyParam('specular_color', pbr.specular.specular_color);
            await applyParam('specular_anisotropy', pbr.specular.specular_anisotropy);
        }

        // Transmission
        if (pbr.transmission) {
            await applyParam('transmission_weight', pbr.transmission.transmission_weight);
            await applyParam('transmission_color', pbr.transmission.transmission_color);
        }

        // Coat
        if (pbr.coat) {
            await applyParam('coat_weight', pbr.coat.coat_weight);
            await applyParam('coat_roughness', pbr.coat.coat_roughness);
        }

        // Sheen
        if (pbr.sheen) {
            await applyParam('sheen_weight', pbr.sheen.sheen_weight);
            await applyParam('sheen_color', pbr.sheen.sheen_color);
            await applyParam('sheen_roughness', pbr.sheen.sheen_roughness);
        }

        // Fuzz
        if (pbr.fuzz && (!pbr.sheen || extractScalar(pbr.fuzz.fuzz_weight) > 0)) {
            await applyParam('fuzz_weight', pbr.fuzz.fuzz_weight);
            await applyParam('fuzz_color', pbr.fuzz.fuzz_color);
            await applyParam('fuzz_roughness', pbr.fuzz.fuzz_roughness);
        }

        // Thin film
        applyOpenPBRThinFilm(material, name => pbr.thin_film?.[name]);

        // Emission
        if (pbr.emission) {
            const emissionColor = extractValue(pbr.emission.emission_color);
            if (emissionColor && Array.isArray(emissionColor)) {
                material.emissive = createColor(emissionColor, 'linear', usdScene);
            }
            if (!skipTextures && usdScene && hasTexture(pbr.emission.emission_color)) {
                material.emissive.setRGB(1, 1, 1);
                const textureId = getTextureId(pbr.emission.emission_color);
                if (textureManager) {
                    textureManager.queueTexture(material, 'emissiveMap', textureId, usdScene);
                } else {
                    const texture = await loadTextureFromUSD(usdScene, textureId, textureCache);
                    if (texture) {
                        material.emissiveMap = texture;
                        material.userData.textures.emissiveMap = { textureId, texture };
                    }
                }
            }
            if (pbr.emission.emission_luminance !== undefined) {
                material.emissiveIntensity = extractScalar(pbr.emission.emission_luminance) ?? 0;
            }
        }

        // Geometry
        if (pbr.geometry) {
            const opacityParam = pbr.geometry.opacity !== undefined ? pbr.geometry.opacity : pbr.geometry.geometry_opacity;
            if (opacityParam !== undefined) {
                const opacityValue = extractScalar(opacityParam);
                if (typeof opacityValue === 'number') {
                    material.opacity = opacityValue;
                    material.transparent = opacityValue < 1.0;
                }
                if (!skipTextures && usdScene && hasTexture(opacityParam)) {
                    const textureId = getTextureId(opacityParam);
                    material.transparent = true;
                    if (textureManager) {
                        textureManager.queueTexture(material, 'alphaMap', textureId, usdScene);
                    } else {
                        const texture = await loadTextureFromUSD(usdScene, textureId, textureCache);
                        if (texture) {
                            material.alphaMap = texture;
                            material.userData.textures.alphaMap = { textureId, texture };
                        }
                    }
                }
            }

            const normalParam = extractNormalParam(pbr.geometry);
            const normalScale = extractNormalMapScale(pbr.geometry);
            await applyNormalMapLoaded(material, normalParam, normalScale, usdScene, textureCache, textureManager, skipTextures);
        }
    }

    // Apply environment map if provided
    if (options.envMap) {
        material.envMap = options.envMap;
        material.envMapIntensity = options.envMapIntensity || 1.0;
    }

    // Set material name
    if (materialData.name) {
        material.name = materialData.name;
    }

    return material;
}

// ============================================================================
// MaterialX NodeGraph Optimizer
// ============================================================================

/**
 * Optimization levels for NodeGraph processing
 */
export {
  NodeGraphOptimizationLevel,
  optimizeNodeGraph,
  analyzeNodeGraph,
  getOptimizationSummary,
  markActiveNodes,
  removeInactiveNodes
} from './LightUSDMaterialXOptimizer.js';

class LightUSDOpenPBR {
    constructor(opts = {}) {
        this.baseColor = opts.baseColor !== undefined ? new THREE.Color(opts.baseColor) : new THREE.Color(1, 1, 1);
        this.opacity = opts.opacity !== undefined ? opts.opacity : 1.0;
        this.metallic = opts.metallic !== undefined ? opts.metallic : 0.0;
        this.roughness = opts.roughness !== undefined ? opts.roughness : 0.5;
        this.emissive = opts.emissive !== undefined ? new THREE.Color(opts.emissive) : new THREE.Color(0, 0, 0);
        this.emissiveIntensity = opts.emissiveIntensity !== undefined ? opts.emissiveIntensity : 0.0;

        // Texture map placeholders
        this.baseColorMap = opts.baseColorMap || null;
        this.metallicRoughnessMap = opts.metallicRoughnessMap || null;
        this.normalMap = opts.normalMap || null;
        this.aoMap = opts.aoMap || null;
        this.emissiveMap = opts.emissiveMap || null;

        // UV transform
        this.uvScale = opts.uvScale || new THREE.Vector2(1, 1);
        this.uvOffset = opts.uvOffset || new THREE.Vector2(0, 0);

        this.name = opts.name || '';
    }

    /**
     * Convert to MeshPhysicalMaterial
     */
    toMeshPhysicalMaterial() {
        const material = new THREE.MeshPhysicalMaterial({
            color: this.baseColor,
            metalness: this.metallic,
            roughness: this.roughness,
            emissive: this.emissive,
            emissiveIntensity: this.emissiveIntensity,
            opacity: this.opacity,
            transparent: this.opacity < 1.0,
            map: this.baseColorMap,
            metalnessMap: this.metallicRoughnessMap,
            roughnessMap: this.metallicRoughnessMap,
            normalMap: this.normalMap,
            aoMap: this.aoMap,
            emissiveMap: this.emissiveMap
        });

        material.name = this.name;
        material.userData.openPBR = this;

        return material;
    }
}

// ============================================================================
// Exports
// ============================================================================

export {
    // Material conversion
    LightUSDOpenPBR,
    convertOpenPBRToMeshPhysicalMaterialLoaded,
    loadTextureFromUSD,
    extractValue,
    extractScalar,
    applyOpenPBRThinFilm,
    hasTexture,
    getTextureId,
    createColor,
    extractNormalMapScale,
    extractNormalParam,
    extractNormalMapScaleFromGetter,
    extractNormalParamFromGetter,
    applyOpenPBRNormalMapFromGetter,
    OPENPBR_TO_THREEJS_MAP,
    OPENPBR_TEXTURE_MAP
};
