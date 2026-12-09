import { Quaternion, Vector3 } from 'three';

const xAxis = new Vector3(1, 0, 0);

export function mujocoJointFrames(bodyToParent, position, axis) {
  const anchor = new Vector3().fromArray(position);
  const direction = new Vector3().fromArray(axis);
  const alignment = direction.lengthSq() > 0
    ? new Quaternion().setFromUnitVectors(xAxis, direction.normalize())
    : new Quaternion();
  const parent = new Quaternion().setFromRotationMatrix(bodyToParent).multiply(alignment);
  const localPos0 = anchor.clone().applyMatrix4(bodyToParent).toArray();
  return {
    axisToken: 'X',
    origin: localPos0,
    localPos0,
    localPos1: anchor.toArray(),
    localRot0: [parent.w, parent.x, parent.y, parent.z],
    localRot1: [alignment.w, alignment.x, alignment.y, alignment.z],
  };
}

export function mujocoWrapGeomNames(tendons) {
  return new Set(tendons.flatMap(tendon => (tendon.path || []).map(point => point.geom).filter(Boolean)));
}
