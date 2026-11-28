#version 330

// Depth only: the shadow map has no colour attachment, so this colour is
// discarded. A program of its own keeps the lighting shader, which samples
// the shadow map, away from the pass that writes it.

out vec4 finalColor;

void main()
{
    finalColor = vec4(1.0);
}
