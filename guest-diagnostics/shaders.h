#pragma once

// Compiled from these embedded strings. No asset or shader files are loaded.
constexpr char computeSource[] = R"hlsl(
cbuffer Keys : register(b0) {
    uint currentKey;
    uint previousKey;
    uint perturb;
}
RWByteAddressBuffer block : register(u0);
RWByteAddressBuffer errorRecord : register(u1);
ByteAddressBuffer upload : register(t0);

uint mixBits(uint x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ (x >> 16);
}

// The upload queue has already copied the CPU pattern into this UAV.
// Every thread reads and overwrites only its own distinct 32-bit word.
[numthreads(256,1,1)]
void StreamCS(uint3 tid : SV_DispatchThreadID) {
    uint offset = tid.x * 4;
    uint inputWord = block.Load(offset);
    block.Store(offset, mixBits(inputWord + currentKey));
}

[numthreads(256,1,1)]
void CS(uint3 tid : SV_DispatchThreadID) {
    uint offset = tid.x * 4;
    uint original = upload.Load(offset);
    if (previousKey != 0) {
        uint expected = mixBits((tid.x ^ 0xa3165b29u) + previousKey);
        uint actual = block.Load(offset);
        if (actual != expected) {
            uint old;
            errorRecord.InterlockedCompareExchange(0, 0, tid.x + 1, old);
            if (old == 0) {
                errorRecord.Store(4, expected);
                errorRecord.Store(8, actual);
            }
        }
    }
    uint result = mixBits(original + currentKey);
    // Self-test alters a single word on the second page of a WARP buffer.
    if (perturb && tid.x == 1024) result ^= 1;
    block.Store(offset, result);
}
)hlsl";

// A procedural scene keeps the entire graphics test in one portable exe.
// Rays march a pair of rotating illuminated hoops above a tiled metal floor.
constexpr char renderSource[] = R"hlsl(
cbuffer View : register(b0) {
    float time;
    float aspect;
    float invWidth;
    float invHeight;
}
float4 VS(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0, 1);
}
float2 rot(float2 p, float angle) {
    float c = cos(angle), s = sin(angle);
    return float2(c*p.x-s*p.y, s*p.x+c*p.y);
}
float2 geometry(float3 p) {
    float2 hit = float2(p.y+1.52, 0);
    p.xz = rot(p.xz, 0.68 + time * 0.40);
    p.xy = rot(p.xy, 0.52 + 0.24 * sin(time));
    float ring = length(float2(length(p.xy)-1.22, p.z))-0.095;
    if (ring < hit.x) hit = float2(ring, 1);
    p.yz = rot(p.yz, 1.23 + time * 0.93);
    ring = length(float2(length(p.xy)-0.91, p.z))-0.069;
    if (ring < hit.x) hit = float2(ring, 2);
    float orb = length(p) - 0.49;
    if (orb < hit.x) hit = float2(orb, 3);
    return hit;
}
float3 normalAt(float3 p) {
    float2 e = float2(0.0012, 0);
    return normalize(float3(geometry(p+e.xyy).x-geometry(p-e.xyy).x,
                            geometry(p+e.yxy).x-geometry(p-e.yxy).x,
                            geometry(p+e.yyx).x-geometry(p-e.yyx).x));
}
float3 sky(float3 d) {
    float3 a = float3(0.002,0.006,0.023) + float3(0.03,0.09,0.18) * pow(1-saturate(abs(d.y)), 9);
    a += float3(1.5,0.44,0.14)*pow(saturate(dot(d,normalize(float3(-1,0.6,0.32)))), 16);
    return a;
}
float4 PS(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * float2(invWidth,invHeight)*2-1;
    uv *= float2(aspect,-1);
    float3 eye = float3(0,0.56,4.6);
    float3 ray = normalize(float3(uv.x,uv.y-0.22,-2.22));
    float3 color = 0;
    float weight = 1;
    [loop] for (int bounce=0; bounce<2; ++bounce) {
        float dist=0;
        float2 hit = 0;
        float3 p = eye;
        [loop] for (int i=0; i<72; ++i) {
            p = eye + ray*dist;
            hit = geometry(p);
            if (hit.x < 0.001 || dist > 28) break;
            dist += hit.x;
        }
        if (dist>28 || hit.x>0.002) {
            color += weight*sky(ray);
            break;
        }
        float3 n = normalAt(p);
        float3 reflected = reflect(ray,n);
        float fresnel = pow(1-saturate(-dot(n,ray)),3);
        float3 key = normalize(float3(-0.6,1,0.35));
        float3 sun = float3(1,0.87,0.64)*pow(saturate(dot(key,reflected)),56);
        float3 base = float3(0.007,0.018,0.04);
        if (hit.y == 0) {
            float2 tile = abs(frac(p.xz*0.65+0.5)-0.5);
            float lines = smoothstep(0.49,0.5,max(tile.x,tile.y));
            float falloff = exp(-0.22*length(p.xz));
            base += float3(0.04,0.3,0.4)*lines*falloff;
            base += float3(0.03,0.32,0.45)*exp(-1.85*dot(p.xz,p.xz));
        } else if (hit.y < 3) {
            base = (hit.y == 1 ? float3(0.02,0.62,0.93) : float3(1,0.26,0.03));
            base *= 2.4 + 1.3*cos(14*atan2(p.y,p.x)+time*2 + VARIANT*0.07);
        } else {
            base = float3(0.2,0.48,0.72)*(0.15+fresnel*2.0);
        }
        float3 lit = base*(0.44+0.86*saturate(dot(n,key)))+sun+fresnel*0.07;
        color += weight*lerp(lit,sky(ray),smoothstep(7,26,dist));
        weight *= hit.y == 0 ? 0.35 : 0.48;
        eye = p+n*0.006;
        ray = reflected;
    }
    color += float3(0.02,0.09,0.18) * exp(-2.3*dot(uv,uv));
    color *= saturate(1.2-0.21*dot(uv,uv));
    return float4(pow(saturate(color/(1+color)), 0.45455),1);
}
)hlsl";
