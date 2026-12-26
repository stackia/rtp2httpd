/** Small WebGL2 helpers shared by the renderer and its passes. */

export interface RenderTarget {
  fbo: WebGLFramebuffer;
  texture: WebGLTexture;
  width: number;
  height: number;
}

/** Texture with immutable storage, bound to the active unit. */
export function createTexture(
  gl: WebGL2RenderingContext,
  format: GLenum,
  width: number,
  height: number,
  filter: GLenum = gl.LINEAR,
): WebGLTexture | null {
  const texture = gl.createTexture();
  if (!texture) return null;
  gl.bindTexture(gl.TEXTURE_2D, texture);
  gl.texStorage2D(gl.TEXTURE_2D, 1, format, width, height);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filter);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filter);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
  return texture;
}

/** Texture that can be drawn to, or null if it cannot be allocated. */
export function createRenderTarget(
  gl: WebGL2RenderingContext,
  format: GLenum,
  width: number,
  height: number,
  filter?: GLenum,
): RenderTarget | null {
  const texture = createTexture(gl, format, width, height, filter);
  if (!texture) return null;
  const fbo = gl.createFramebuffer();
  if (!fbo) {
    gl.deleteTexture(texture);
    return null;
  }
  const target = { fbo, texture, width, height };
  gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
  gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
  const status = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
  gl.bindFramebuffer(gl.FRAMEBUFFER, null);
  if (status !== gl.FRAMEBUFFER_COMPLETE) {
    deleteRenderTarget(gl, target);
    return null;
  }
  return target;
}

export function deleteRenderTarget(gl: WebGL2RenderingContext, target: RenderTarget): void {
  gl.deleteFramebuffer(target.fbo);
  gl.deleteTexture(target.texture);
}

function compileShader(gl: WebGL2RenderingContext, type: GLenum, source: string): WebGLShader {
  const shader = gl.createShader(type);
  if (!shader) {
    throw new Error("Failed to create shader");
  }
  gl.shaderSource(shader, source);
  gl.compileShader(shader);
  if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS) && !gl.isContextLost()) {
    const info = gl.getShaderInfoLog(shader);
    gl.deleteShader(shader);
    throw new Error(`Shader compile failed: ${info}`);
  }
  return shader;
}

export function createProgram(gl: WebGL2RenderingContext, vertexSource: string, fragmentSource: string): WebGLProgram {
  const program = gl.createProgram();
  if (!program) {
    throw new Error("Failed to create program");
  }
  let vs: WebGLShader | null = null;
  let fs: WebGLShader | null = null;
  try {
    vs = compileShader(gl, gl.VERTEX_SHADER, vertexSource);
    fs = compileShader(gl, gl.FRAGMENT_SHADER, fragmentSource);
    gl.attachShader(program, vs);
    gl.attachShader(program, fs);
    gl.linkProgram(program);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS) && !gl.isContextLost()) {
      throw new Error(`Program link failed: ${gl.getProgramInfoLog(program)}`);
    }
    return program;
  } catch (error) {
    gl.deleteProgram(program);
    throw error;
  } finally {
    // Also release a successfully compiled vertex shader if fragment compilation fails.
    if (vs) gl.deleteShader(vs);
    if (fs) gl.deleteShader(fs);
  }
}

/**
 * Vertex shader emitting a fullscreen triangle from gl_VertexID (no vertex buffers needed).
 * v_texCoord has (0,0) at the top-left of the video frame (texel row 0 = top video row,
 * so Y is flipped relative to clip space). Field parity math relies on this orientation.
 */
export const FULLSCREEN_VERTEX_SHADER = /*glsl*/ `#version 300 es
out vec2 v_texCoord;
void main() {
  vec2 pos = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  v_texCoord = vec2(pos.x, 1.0 - pos.y);
  gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
`;

/**
 * Vertex shader for presenters, which may sample either orientation depending
 * on whether a source stage ran first: framebuffer-backed textures use
 * WebGL's native bottom-left origin (no flip), while a raw DOM video upload
 * fed to a presenter directly (no source stage) needs the same Y-flip as
 * `FULLSCREEN_VERTEX_SHADER`. `u_flipY` selects which one applies per draw.
 */
export const FRAMEBUFFER_VERTEX_SHADER = /*glsl*/ `#version 300 es
uniform bool u_flipY;
out vec2 v_texCoord;
void main() {
  vec2 pos = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  v_texCoord = u_flipY ? vec2(pos.x, 1.0 - pos.y) : pos;
  gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
`;
