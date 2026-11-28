#version 330

// Shadow-map pass: positions only, one instanced draw per mesh (the same
// per-instance world matrices as lighting.vs).

in vec3 vertexPosition;
layout(location = 9) in mat4 instanceTransform; // world matrix (9-12), as in lighting.vs

uniform mat4 mvp;           // the light's view-projection

void main()
{
    gl_Position = mvp * instanceTransform * vec4(vertexPosition, 1.0);
}
