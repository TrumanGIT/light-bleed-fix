cbuffer FaceConstants : register(b0)
{
	row_major float4x4 ViewProj;
	float Radius;
	float Contrast;
	float2 Pad;
};

struct VertexInput
{
	float3 Position : POSITION;
};

struct VertexOutput
{
	float4 Position : SV_Position;
	float3 Relative : TEXCOORD0;
};

VertexOutput VSMain(VertexInput input)
{
	VertexOutput output;
	output.Position = mul(ViewProj, float4(input.Position, 1.0f));
	output.Relative = input.Position;
	return output;
}

float DepthFor(VertexOutput input)
{
	return saturate(length(input.Relative) / max(Radius, 1e-6f));
}

float DepthPSMain(VertexOutput input) : SV_Depth
{
	return DepthFor(input);
}

cbuffer PreviewConstants : register(b1)
{
	float PreviewContrast;
	float3 PreviewPad;
};

Texture2DArray DepthTexture : register(t0);
SamplerState PointClamp : register(s0);

struct PreviewVSOutput
{
	float4 Position : SV_Position;
	float2 UV : TEXCOORD0;
};

PreviewVSOutput PreviewVS(uint id : SV_VertexID)
{
	PreviewVSOutput output;
	const float2 uv = float2(((id << 1) & 2), id & 2);
	output.Position = float4(uv * float2(2, -2) + float2(-1, 1), 0.0f, 1.0f);
	output.UV = uv;
	return output;
}

float4 PreviewPSMain(PreviewVSOutput input) : SV_Target0
{
	float depth = DepthTexture.Sample(PointClamp, float3(input.UV, 0.0f)).r;
	depth = saturate((depth - 0.5f) * PreviewContrast + 0.5f);
	return float4(depth, depth, depth, 1.0f);
}