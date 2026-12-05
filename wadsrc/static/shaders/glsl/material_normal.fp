/*
** material_normal.fp
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2013-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

vec3 lightContribution(int i, vec3 normal, float specular)
{
	vec4 lightpos = lights[i];
	vec4 lightcolor = lights[i+1];
	vec4 lightspot1 = lights[i+2];
	vec4 lightspot2 = lights[i+3];

	float lightdistance = distance(lightpos.xyz, pixelpos.xyz);
	if (lightpos.w < lightdistance)
		return vec3(0.0); // Early out lights touching surface but not this fragment

	vec3 lightdir = normalize(lightpos.xyz - pixelpos.xyz);
	float dotprod = dot(normal, lightdir);
	// HEADoom: hc_autonormal_shadowlift (uHCSunIn.w) pulls bump faces turned from the light toward the flat surface's shading.
	if (dot(vWorldNormal.xyz, vWorldNormal.xyz) > 0.5)
		dotprod = max(dotprod, mix(dotprod, dot(normalize(vWorldNormal.xyz), lightdir), uHCSunIn.w));
	if (dotprod < -0.0001) return vec3(0.0);	// light hits from the backside. This can happen with full sector light lists and must be rejected for all cases. Note that this can cause precision issues.

	float attenuation = clamp((lightpos.w - lightdistance) / lightpos.w, 0.0, 1.0);

	if (lightspot1.w == 1.0)
		attenuation *= spotLightAttenuation(lightpos, lightspot1.xyz, lightspot2.x, lightspot2.y);

	if (lightcolor.a < 0.0) // Sign bit is the attenuated light flag
	{
		attenuation *= clamp(dotprod, 0.0, 1.0);
	}

	if (attenuation > 0.0) // Skip shadow map test if possible
	{
		attenuation *= shadowAttenuation(lightpos, lightcolor.a);
#ifdef AUTONORMAL
		if (specular > 0.0)
		{
			vec3 viewdir = normalize(uCameraPos.xyz - pixelpos.xyz);
			vec3 halfdir = normalize(viewdir + lightdir);
			attenuation *= 1.0 + specular * pow(max(0.0, dot(normal, halfdir)), 16.0);
		}
#endif
		return lightcolor.rgb * attenuation;
	}
	else
	{
		return vec3(0.0);
	}
}

vec3 ProcessMaterialLight(Material material, vec3 color)
{
	vec4 dynlight = hcDynLight();
	vec3 normal = material.Normal;

	// HEADoom: surface relief from the shadow light: sky direction outdoors (0x400000), none under a map-colored
	// ceiling (0x800000), the indoor direction elsewhere. The dark side is lifted by hc_autonormal_shadowlift (uHCSunIn.w).
	if (uHCSun.w > 0.0 && (uTextureMode & 0x800000) == 0 && dot(vWorldNormal.xyz, vWorldNormal.xyz) > 0.5)
	{
		vec3 sunDir = (uTextureMode & 0x400000) != 0 ? uHCSun.xyz : uHCSunIn.xyz;
		float relief = 1.0 + uHCSun.w * (dot(normal, sunDir) - dot(normalize(vWorldNormal.xyz), sunDir));
		if (relief < 1.0) relief = mix(relief, 1.0, uHCSunIn.w);
		color *= clamp(relief, 0.8, 1.25);
	}

	if (uLightIndex >= 0)
	{
		ivec4 lightRange = ivec4(lights[uLightIndex]) + ivec4(uLightIndex + 1);
		if (lightRange.z > lightRange.x)
		{
			// modulated lights
			for(int i=lightRange.x; i<lightRange.y; i+=4)
			{
				dynlight.rgb += lightContribution(i, normal, material.SpecularLevel);
			}

			// subtractive lights
			for(int i=lightRange.y; i<lightRange.z; i+=4)
			{
				dynlight.rgb -= lightContribution(i, normal, material.SpecularLevel);
			}
		}
	}

	vec3 frag;

	if ( uLightBlendMode == 1 )
	{	// COLOR_CORRECT_CLAMPING
		vec3 lightcolor = color + desaturate(dynlight).rgb;
		frag = material.Base.rgb * ((lightcolor / max(max(max(lightcolor.r, lightcolor.g), lightcolor.b), 1.4) * 1.4));
	}
	else if ( uLightBlendMode == 2 )
	{	// UNCLAMPED
		frag = material.Base.rgb * (color + desaturate(dynlight).rgb);
	}
	else
	{
		frag = material.Base.rgb * clamp(color + desaturate(dynlight).rgb, 0.0, 1.4);
	}

	if (uLightIndex >= 0)
	{
		ivec4 lightRange = ivec4(lights[uLightIndex]) + ivec4(uLightIndex + 1);
		if (lightRange.w > lightRange.z)
		{
			vec4 addlight = vec4(0.0,0.0,0.0,0.0);

			// additive lights
			for(int i=lightRange.z; i<lightRange.w; i+=4)
			{
				addlight.rgb += lightContribution(i, normal, material.SpecularLevel);
			}

			frag = clamp(frag + desaturate(addlight).rgb, 0.0, 1.0);
		}
	}

	return frag;
}
