/*
 * PitchLab - Dear ImGui OpenGL3 backend glue for DPF (Package I, Step 1).
 *
 * DPF's OpenGL3 UI provides a real GL 3.2 core context. Dear ImGui's OpenGL3
 * backend ships its own portable generated loader (imgl3w); using it instead
 * of system <GL/gl.h>/<GL/glext.h> keeps the UI buildable on Linux, macOS and
 * Windows (MinGW-w64 GL headers only declare GL 1.1).
 */
#include "imgui_impl_opengl3.cpp"

namespace pldpf {

/* Restore the DPF GL program after ImGui rendering. Kept in this translation
 * unit because imgl3w's function pointers are private to the included backend. */
void imguiGlUseProgram(unsigned int program)
{
    glUseProgram(static_cast<GLuint>(program));
}

} // namespace pldpf
