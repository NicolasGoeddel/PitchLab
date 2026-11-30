/*
 * PitchLab - Dear ImGui OpenGL3 backend glue for DPF (Package I, Step 1).
 *
 * DPF's OpenGL3 UI provides a real GL 3.2 core context. Instead of shipping
 * ImGui's own GL loader we let ImGui's opengl3 backend use the system GL
 * prototypes (GL_GLEXT_PROTOTYPES) - DPF links the same libGL/dgl-system-libs.
 */
#if !defined(GL_GLEXT_PROTOTYPES)
# define GL_GLEXT_PROTOTYPES
#endif

#include <GL/gl.h>
#include <GL/glext.h>

#define IMGUI_IMPL_OPENGL_LOADER_CUSTOM
#include "imgui_impl_opengl3.cpp"
