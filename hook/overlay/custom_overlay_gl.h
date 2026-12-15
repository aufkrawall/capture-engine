/**
 * Custom Overlay - OpenGL Backend
 *
 * Hybrid implementation with:
 * - Modern path (GL 3.0+): Uses shaders, VAO, VBO
 * - Legacy path (GL < 3.0): Fixed-function pipeline fallback
 */

#pragma once

#include <GL/gl.h>
#include <windows.h>
#include "common/overlay/custom_overlay.h"
#include "hook/opengl/gl_overlay_state_policy.h"
#include "legacy_overlay_cache.h"

namespace CustomOverlay {

class OpenGLBackend : public RendererBackend {
public:
    OpenGLBackend();
    virtual ~OpenGLBackend();

    bool Initialize(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) override;
    bool UpdateFontTexture(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) override;
    void Shutdown() override;

    void Render(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight) override;

    // The clean copies that carry the overlay too: framebuffer object names of the default framebuffer's size, in
    // the current context, drawn with the same geometry and state right after it.
    void SetMirrorRenderTargets(const MirrorTargets& targets) override {
        mirrorTargets = targets;
    }

private:
    GLuint fontTextureId = 0;
    int texWidth = 0;
    int texHeight = 0;
    bool initialized = false;
    bool useModernPath = false;
    HGLRC legacyProbeContext = nullptr;
    bool legacyMatrixChecked = false;
    bool legacyMatrixValid = true;
    bool legacyArrayChecked = false;
    bool legacyArrayProbeSucceeded = false;
    MirrorTargets mirrorTargets;
    // Which application state this context lets the overlay save and restore.
    ce::gl_overlay_state::Capabilities stateCaps;

    struct ModernResources {
        GLuint programTextured = 0;
        GLuint programSolid = 0;
        GLuint vao = 0;
        GLuint vbo = 0;
        GLuint ibo = 0;
        GLint uViewportTextured = -1;
        GLint uViewportSolid = -1;
        GLint uTexture = -1;
        bool valid = false;
    } modern;

    bool InitModernPath();
    void ShutdownModernPath();
    void ResolveStateCapabilities(int major, int minor);
    void RenderModern(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                      const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight);
    void RenderLegacy(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                      const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight);

    static GLuint CompileShader(GLenum type, const char* source);
    static GLuint LinkProgram(GLuint vs, GLuint fs);
};

}  // namespace CustomOverlay
