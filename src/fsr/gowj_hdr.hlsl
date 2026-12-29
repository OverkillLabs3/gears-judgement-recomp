// gowj - the finished picture for a screen in HDR mode (HDR10: BT.2020 primaries, PQ).
// The game's own output ends at white. Ordinary brightness goes to the player's paper white; what is bright in the
// game's picture without its HUD reaches further, up to what the screen can show, so text and menus never glare.
// fxc /T ps_5_0 /E PSHdr /O3 /Vn g_hdr_ps /Fh g_hdr_ps.h gowj_hdr.hlsl
cbuffer C : register(b0) {
  float2 Size;
  float Paper;    // cd/m2
  float Peak;     // cd/m2
  uint HasWorld;
};
Texture2D Finished : register(t0);
Texture2D World : register(t1);
SamplerState LinearClamp : register(s0);

// What Windows does with an SDR game on an HDR desktop, so that shadows look the same with HDR on and off.
float3 Linear(float3 v) {
  v = saturate(v);
  return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

float3 Pq(float3 nits) {
  const float3 y = pow(saturate(nits / 10000.0), 0.1593017578125);
  return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}

float4 PSHdr(float4 pos : SV_Position) : SV_Target {
  const float3 c = Linear(Finished.Load(int3(pos.xy, 0)).rgb);
  float boost = 1.0;
  if (HasWorld) {
    const float3 w = Linear(World.SampleLevel(LinearClamp, pos.xy / Size, 0).rgb);
    const float x = saturate((max(w.r, max(w.g, w.b)) - 0.35) / 0.65);
    boost += (max(Peak / Paper, 1.0) - 1.0) * x * x;
  }
  const float3x3 to2020 = {0.627404, 0.329283, 0.043313, 0.069097, 0.919540, 0.011362, 0.016391, 0.088013, 0.895595};
  const float noise = frac(52.9829189 * frac(dot(floor(pos.xy), float2(0.06711056, 0.00583715)))) - 0.5;
  return float4(Pq(mul(to2020, c) * boost * Paper) + noise / 1023.0, 1.0);
}
