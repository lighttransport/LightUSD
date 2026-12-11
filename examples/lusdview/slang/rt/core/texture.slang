// Backend-independent texture coordinate helpers.
module texture;

public float swWrap(float x, int mode) {
  if (mode == 0 || mode == 3) return clamp(x, 0.0, 1.0);
  return mode == 2 ? (int(floor(x)) & 1) != 0 ? 1.0 - frac(x) : frac(x)
                   : frac(x);
}

public struct RtTexDesc {
  public int offset; public int width; public int height; public int wrapS; public int wrapT; public int srgb; public int isUdim;
  public int isPtex; public int ptexCols; public int ptexRows; public int ptexTileEdge;
  public int ptexRectTexelOffset; public int ptexFaceCount; public int ptexMipLevels; public int mipCount; public int firstMip;
  public int imageSlot; public int udimLayer[100];
};

public float swTexChannel(float4 value, int channel) {
  return channel == 1 ? value.g
       : channel == 2 ? value.b
       : channel == 3 ? value.a : value.r;
}
