#version 330

// Every draw through this shader is instanced: one draw call per mesh, with
// each object's world matrix and material in per-instance attributes
// (me::render fills them; see InstanceData in renderer.cpp).

// Input vertex attributes
in vec3 vertexPosition;
in vec2 vertexTexCoord;
in vec3 vertexNormal;
in vec4 vertexColor;

// Per-instance attributes, at locations above the ones raylib binds for
// mesh data (instanceTransform is raylib's own name and slot).
layout(location = 9)  in mat4 instanceTransform; // world matrix (9-12)
layout(location = 13) in vec4 instanceColor;    // shape colour / model tint
layout(location = 14) in vec4 instanceAlbedo;   // MaterialComponent albedo
layout(location = 15) in vec4 instanceMaterial; // roughness, metallic, emission, has a material (0/1)

// Input uniform values
uniform mat4 mvp;           // view-projection: the model matrix is per instance

// Output vertex attributes (to fragment shader)
out vec3 fragPosition;
out vec2 fragTexCoord;
out vec3 fragNormal;
out vec4 fragColor;
flat out vec4 fragAlbedo;
flat out vec4 fragMaterial;

void main()
{
    vec4 worldPosition = instanceTransform * vec4(vertexPosition, 1.0);

    // Send vertex attributes to fragment shader
    fragPosition = worldPosition.xyz;
    fragTexCoord = vertexTexCoord;
    fragColor = vertexColor * instanceColor;
    fragAlbedo = instanceAlbedo;
    fragMaterial = instanceMaterial;

    // Normals through the inverse transpose, so uneven scale keeps them
    // perpendicular to the surface
    fragNormal = normalize(transpose(inverse(mat3(instanceTransform))) * vertexNormal);

    // Calculate final vertex position
    gl_Position = mvp * worldPosition;
}
