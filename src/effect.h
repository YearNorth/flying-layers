/*
FlyingLayers for OBS Studio
Copyright (C) 2026 YearNorth

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

// The shader is compiled into the plugin, so it works even when only the
// plugin binary is installed.
static const char *const kFlyingLayersEffect = R"EFFECT(
// Draws a premultiplied-alpha texture with an extra opacity, optionally
// showing only part of it (uv_offset, uv_scale) for crops.
// The vertex shader and sampler follow libobs/data/default.effect of
// OBS Studio (GPL-2.0-or-later).
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float opacity;
uniform float2 uv_offset;
uniform float2 uv_scale;

sampler_state def_sampler {
	Filter   = Linear;
	AddressU = Clamp;
	AddressV = Clamp;
};

struct VertInOut {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

VertInOut VSDefault(VertInOut vert_in)
{
	VertInOut vert_out;
	vert_out.pos = mul(float4(vert_in.pos.xyz, 1.0), ViewProj);
	vert_out.uv  = uv_offset + vert_in.uv * uv_scale;
	return vert_out;
}

float4 PSDraw(VertInOut vert_in) : TARGET
{
	return image.Sample(def_sampler, vert_in.uv) * opacity;
}

technique Draw
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSDraw(vert_in);
	}
}

// Fading layers in SDR. The texture is read as sRGB, so it is filtered in
// linear light as OBS filters a scene item's texture; the opacity is applied
// to gamma-encoded values, as the Fade transition of OBS does, so a half
// fade looks half as bright. The conversions follow libobs/data/color.effect.
uniform float weight;

float srgb_to_linear_channel(float u)
{
	return (u <= 0.04045) ? (u / 12.92) : pow((u + 0.055) / 1.055, 2.4);
}

float srgb_to_nonlinear_channel(float u)
{
	return (u <= 0.0031308) ? (12.92 * u) : ((1.055 * pow(u, 1.0 / 2.4)) - 0.055);
}

float3 to_nonlinear(float3 c)
{
	c = max(c, float3(0.0, 0.0, 0.0));
	return float3(srgb_to_nonlinear_channel(c.r), srgb_to_nonlinear_channel(c.g), srgb_to_nonlinear_channel(c.b));
}

float3 to_linear(float3 c)
{
	return float3(srgb_to_linear_channel(c.r), srgb_to_linear_channel(c.g), srgb_to_linear_channel(c.b));
}

// A fading layer drawn sharp: blended over the output in gamma.
float4 PSDrawFade(VertInOut vert_in) : TARGET
{
	float4 c = image.Sample(def_sampler, vert_in.uv);
	c.rgb = to_nonlinear(c.rgb);
	return c * opacity;
}

technique DrawFade
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSDrawFade(vert_in);
	}
}

// Motion blur of a fading layer: each sample faded as above, then summed in
// linear light with its weight; the sum is encoded again and blended over
// the output like a sharp fading layer.
float4 PSDrawToLinear(VertInOut vert_in) : TARGET
{
	float4 c = image.Sample(def_sampler, vert_in.uv);
	c.rgb = to_nonlinear(c.rgb);
	c *= opacity;
	c.rgb = to_linear(c.rgb);
	return c * weight;
}

float4 PSDrawFromLinear(VertInOut vert_in) : TARGET
{
	float4 c = image.Sample(def_sampler, vert_in.uv);
	c.rgb = to_nonlinear(c.rgb);
	return c * opacity;
}

technique DrawToLinear
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSDrawToLinear(vert_in);
	}
}

technique DrawFromLinear
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSDrawFromLinear(vert_in);
	}
}
)EFFECT";
