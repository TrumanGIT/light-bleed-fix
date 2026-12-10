#ifndef LIGHT_BLEED_FIX_HLSLI
#define LIGHT_BLEED_FIX_HLSLI

namespace LightBleedFix
{
	static const uint LightFlag = (1u << 16);

	struct OccluderLight
	{
		float3 PositionWS;  // absolute world position (NOT camera-relative)
		float Radius;       // radius the cube was built with
		uint Slot;          // cube index in the cube array
		uint Enabled;       // 0 = unused entry
		float2 Pad;
	};

	TextureCubeArray<float> CubeDepth : register(t38);
	StructuredBuffer<OccluderLight> Lights : register(t39);

	static const uint MaxLights = 8;
	static const float Bias = 0.01;        // in dist/radius units
	static const float MatchDistSq = 0.0625;  // 0.25 game units

	// lightPos and pixelPos are camera-relative (same space as light.positionWS / input.WorldPosition)
	float GetVisibility(float3 lightPos, float3 pixelPos, SamplerState samp)
	{
		float3 lightWS = lightPos + FrameBuffer::CameraPosAdjust.xyz;
		uint best = 0xFFFFFFFFu;
		float bestSq = MatchDistSq;

		[loop] for (uint i = 0; i < MaxLights; i++) {
			OccluderLight o = Lights[i];
			if (o.Enabled == 0)
				continue;

			float3 d = lightWS - o.PositionWS;
			float distSq = dot(d, d);
			if (distSq > MatchDistSq)
				continue;
			if (best == 0xFFFFFFFFu || distSq < bestSq) {
				bestSq = distSq;
				best = i;
			}
		}
		if (best == 0xFFFFFFFFu)
			return 1.0;

		OccluderLight o = Lights[best];
		float3 toPixel = pixelPos - lightPos;
		float dist = length(toPixel) / o.Radius;
		float stored = CubeDepth.SampleLevel(samp, float4(toPixel, (float)o.Slot), 0);
		return (dist - Bias <= stored) ? 1.0 : 0.0;
	}
}

#endif