/*
** shadowmap.fp
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

layout(location=0) in vec2 TexCoord;
layout(location=0) out vec4 FragColor;

// A node in an AABB binary tree with lines stored in the leaf nodes
struct GPUNode
{
	vec2 aabb_min;  // Min xy values for the axis-aligned box containing the node and its subtree
	vec2 aabb_max;  // Max xy values
	int left;       // Left subnode index
	int right;      // Right subnode index
	int line_index; // Line index if it is a leaf node, otherwise -1
	int padding;    // Unused - maintains 16 byte alignment
};

// 2D line segment, referenced by leaf nodes
struct GPULine
{
	vec2 pos;       // Line start position
	vec2 delta;     // Line end position - line start position
	vec4 fz;        // HEADoom: front floor at v1, v2, front ceiling at v1, v2
	vec4 bz;        // back floor, back ceiling (one-sided: floor 1e6, ceiling -1e6 = no opening)
};

layout(std430, binding = 4) buffer LightNodes
{
	GPUNode nodes[];
};

layout(std430, binding = 5) buffer LightLines
{
	GPULine lines[];
};

layout(std430, binding = 6) buffer LightList
{
	vec4 lights[];
};

// Overlap test between line segment and axis-aligned bounding box. Returns true if they overlap.
bool overlapRayAABB(vec2 ray_start2d, vec2 ray_end2d, vec2 aabb_min2d, vec2 aabb_max2d)
{
	// To do: simplify test to use a 2D test
	vec3 ray_start = vec3(ray_start2d, 0.0);
	vec3 ray_end = vec3(ray_end2d, 0.0);
	vec3 aabb_min = vec3(aabb_min2d, -1.0);
	vec3 aabb_max = vec3(aabb_max2d, 1.0);

	vec3 c = (ray_start + ray_end) * 0.5f;
	vec3 w = ray_end - c;
	vec3 h = (aabb_max - aabb_min) * 0.5f; // aabb.extents();

	c -= (aabb_max + aabb_min) * 0.5f; // aabb.center();

	vec3 v = abs(w);

	if (abs(c.x) > v.x + h.x || abs(c.y) > v.y + h.y || abs(c.z) > v.z + h.z)
		return false; // disjoint;

	if (abs(c.y * w.z - c.z * w.y) > h.y * v.z + h.z * v.y ||
		abs(c.x * w.z - c.z * w.x) > h.x * v.z + h.z * v.x ||
		abs(c.x * w.y - c.y * w.x) > h.x * v.y + h.y * v.x)
		return false; // disjoint;

	return true; // overlap;
}

// Intersection test between two line segments.
// Returns the intersection point as a value between 0-1 on the ray line segment. 1.0 if there was no hit.
// t_line: where on the line it was hit (0 = v1, 1 = v2).
float intersectRayLine(vec2 ray_start, vec2 ray_end, int line_index, vec2 raydelta, float rayd, float raydist2, out float t_line)
{
	const float epsilon = 0.0000001;
	GPULine line = lines[line_index];

	vec2 raynormal = vec2(raydelta.y, -raydelta.x);

	t_line = 0.0;
	float den = dot(raynormal, line.delta);
	if (abs(den) > epsilon)
	{
		t_line = (rayd - dot(raynormal, line.pos)) / den;
		if (t_line >= 0.0 && t_line <= 1.0)
		{
			vec2 linehitdelta = line.pos + line.delta * t_line - ray_start;
			float t = dot(raydelta, linehitdelta) / raydist2;
			return t > 0.0 ? t : 1.0;
		}
	}

	return 1.0;
}

// HEADoom: height blockers. A two-sided line with an opening lets light through between its floor (lo) and ceiling (hi).
// Seen from the light as elevation slopes (height over distance), a pixel past a blocker at distance d is in its shadow
// when its own slope is under the floor blocker's (s = (lo - lightz) / d) or over the ceiling blocker's. Per ray the
// nearest blockers are gathered by distance; only those that raise the floor slope (lower the ceiling slope) seen so
// far can shadow anything, and the first two floor and first ceiling ones of those are kept (hcFinish). Shut openings
// are solid walls. shortcut: past the 8 nearest floor (4 ceiling) blockers or a third rise, far ledges leak; 3D floors
// do not block. Upgrade to more slots if that shows.
float lightZ;
vec4 hcLow = vec4(0.0, 65000.0, 0.0, 65000.0);	// (slope, distance) x 2
vec2 hcUp = vec2(0.0, 65000.0);
vec2 hcF[8]; int hcNF = 0;	// floor blockers (slope, distance), nearest first
vec2 hcC[4]; int hcNC = 0;	// ceiling blockers

void hcAddF(vec2 b)
{
	if (hcNF == 8 && b.y >= hcF[7].y) return;
	int i = min(hcNF, 7);
	while (i > 0 && hcF[i - 1].y > b.y) { hcF[i] = hcF[i - 1]; i--; }
	hcF[i] = b; hcNF = min(hcNF + 1, 8);
}

void hcAddC(vec2 b)
{
	if (hcNC == 4 && b.y >= hcC[3].y) return;
	int i = min(hcNC, 3);
	while (i > 0 && hcC[i - 1].y > b.y) { hcC[i] = hcC[i - 1]; i--; }
	hcC[i] = b; hcNC = min(hcNC + 1, 4);
}

// keep the blockers that change the shadow line (rising floor slopes, falling ceiling slopes): the nearest three of
// either kind share the three slots; a ceiling one is stored with a negative distance (main.fp heightShadow)
void hcFinish()
{
	vec2 slot[3] = vec2[3](vec2(0.0, 65000.0), vec2(0.0, 65000.0), vec2(0.0, 65000.0));
	int i = 0, j = 0, k = 0;
	float mf = -1e9, mc = 1e9;
	while (k < 3 && (i < hcNF || j < hcNC))
	{
		bool takeF = j >= hcNC || (i < hcNF && hcF[i].y <= hcC[j].y);
		if (takeF) { if (hcF[i].x > mf) { mf = hcF[i].x; slot[k++] = hcF[i]; } i++; }
		else { if (hcC[j].x < mc) { mc = hcC[j].x; slot[k++] = vec2(hcC[j].x, -hcC[j].y); } j++; }
	}
	hcLow = vec4(slot[0], slot[1]);
	hcUp = slot[2];
}

// opening at the hit; true when it is shut (solid)
bool lineShut(int line_index, float t_line, out float lo, out float hi)
{
	GPULine l = lines[line_index];
	float ff = mix(l.fz.x, l.fz.y, t_line), fc = mix(l.fz.z, l.fz.w, t_line);
	float bf = mix(l.bz.x, l.bz.y, t_line), bc = mix(l.bz.z, l.bz.w, t_line);
	lo = max(ff, bf);
	hi = min(fc, bc);
	return hi <= lo;
}

void addBlocker(int line_index, float t_line, float d, vec2 lightpos)
{
	GPULine l = lines[line_index];
	bool back = (lightpos.y - l.pos.y) * l.delta.x + (l.pos.x - lightpos.x) * l.delta.y > 0.0;
	vec4 nz = back ? l.bz : l.fz, fz = back ? l.fz : l.bz;
	float nearF = mix(nz.x, nz.y, t_line), farF = mix(fz.x, fz.y, t_line);
	float nearC = mix(nz.z, nz.w, t_line), farC = mix(fz.z, fz.w, t_line);
	float lo = max(nearF, farF), hi = min(nearC, farC);
	d = max(d, 1.0);
	// the light is inside the near sector: a light set on or past its floor/ceiling must not make every line an endless blocker
	float lightZ = clamp(lightZ, nearF + 1.0, max(nearC - 1.0, nearF + 1.0));
	if (farF < nearF - 0.5 || lightZ < lo - 0.5)
	{
		hcAddF(vec2((lo - lightZ) / d, d));
	}
	if (farC > nearC + 0.5 || lightZ > hi + 0.5)
	{
		hcAddC(vec2((hi - lightZ) / d, d));
	}
}

// Returns true if an AABB tree node is a leaf node. Leaf nodes contains a line.
bool isLeaf(int node_index)
{
	return nodes[node_index].line_index != -1;
}

// Perform ray intersection test between the ray line segment and all the lines in the AABB binary tree.
// Returns the intersection point as a value between 0-1 on the ray line segment. 1.0 if there was no hit.
// collect = false: nearest solid hit (one-sided or shut). collect = true: height blockers before ray_end.
float rayTest(vec2 ray_start, vec2 ray_end, bool collect)
{
	vec2 raydelta = ray_end - ray_start;
	float raydist2 = dot(raydelta, raydelta);
	vec2 raynormal = vec2(raydelta.y, -raydelta.x);
	float rayd = dot(raynormal, ray_start);
	if (raydist2 < 1.0)
		return 1.0;

	float t = 1.0;

	// Walk the AABB binary tree searching for nodes touching the ray line segment's AABB box.
	// When it reaches a leaf node, use a line segment intersection test to see if we got a hit.

	int stack[32];
	int stack_pos = 1;
	stack[0] = NodesCount - 1;
	while (stack_pos > 0)
	{
		int node_index = stack[stack_pos - 1];

		if (!overlapRayAABB(ray_start, ray_end, nodes[node_index].aabb_min, nodes[node_index].aabb_max))
		{
			stack_pos--;
		}
		else if (isLeaf(node_index))
		{
			int li = nodes[node_index].line_index;
			float t_line;
			float hit = intersectRayLine(ray_start, ray_end, li, raydelta, rayd, raydist2, t_line);
			if (hit < 1.0)
			{
				float lo, hi;
				bool shut = lineShut(li, t_line, lo, hi);
				if (!collect && shut) t = min(t, hit);
				else if (collect && !shut) addBlocker(li, t_line, hit * sqrt(raydist2), ray_start);
			}
			stack_pos--;
		}
		else if (stack_pos == 32)
		{
			stack_pos--; // stack overflow
		}
		else
		{
			stack[stack_pos - 1] = nodes[node_index].left;
			stack[stack_pos] = nodes[node_index].right;
			stack_pos++;
		}
	}

	return t;
}

void main()
{
	// Find the light that belongs to this texel in the shadowmap texture we output to:

	int lightIndex = int(gl_FragCoord.y);

	vec4 light = lights[lightIndex];
	float radius = light.w;
	vec2 lightpos = light.xy;

	if (radius > 0.0)
	{
		// We found an active light. Calculate the ray direction for the texel.
		//
		// The texels are laid out so that there are four projections:
		//
		// * top-left to top-right
		// * top-right to bottom-right
		// * bottom-right to bottom-left
		// * bottom-left to top-left
		//
		vec2 raydir;
		float u = gl_FragCoord.x / ShadowmapQuality * 4.0;
		switch (int(u))
		{
		case 0: raydir = vec2(u * 2.0 - 1.0, 1.0); break;
		case 1: raydir = vec2(1.0, 1.0 - (u - 1.0) * 2.0); break;
		case 2: raydir = vec2(1.0 - (u - 2.0) * 2.0, -1.0); break;
		case 3: raydir = vec2(-1.0, (u - 3.0) * 2.0 - 1.0); break;
		}

		// Find the position for the ray starting at the light position and travelling until light contribution is zero:
		vec2 pixelpos = lightpos + raydir * radius;

		// Check if we hit any line between the light and the end position:
		float t = rayTest(lightpos, pixelpos, false);

		// Calculate the square distance for the hit, if any:
		vec2 delta = (pixelpos - lightpos) * t;
		float dist2 = dot(delta, delta);

		// HEADoom: height blockers in front of the wall, packed as half floats (slope, distance) in g, b (floor) and a (ceiling)
		lightZ = light.z;
		if (t > 0.001) { rayTest(lightpos, lightpos + delta, true); hcFinish(); }
		FragColor = vec4(dist2, uintBitsToFloat(packHalf2x16(hcLow.xy)), uintBitsToFloat(packHalf2x16(hcLow.zw)), uintBitsToFloat(packHalf2x16(hcUp)));
	}
	else
	{
		FragColor = vec4(1.0, uintBitsToFloat(packHalf2x16(vec2(0.0, 65000.0))), uintBitsToFloat(packHalf2x16(vec2(0.0, 65000.0))), uintBitsToFloat(packHalf2x16(vec2(0.0, 65000.0))));
	}
}
