#include <GLFW/glfw3.h>

#include "arcball.h"
#include "camera3d.h"
#include "cube.h"
#include "error.h"
#include "graphicsmath.h"
#include "luxor/luxor.h"
#include "node.h"
#include "phongmaterial.h"
#include "pipeline.h"
#include "pointlight.h"
#include "sampler.h"
#include "shader.h"
#include "skybox.h"
#include "sphere.h"
#include "state.h"
#include "texcube.h"
#include "textureset.h"
#include "transform.h"
#include "wgpucontext.h"

#include <cassert>
#include <cstdio>

static const float viewer_pos[3] = {3.2f, 2.8f, 4.8f};
static const Vec4 kLightPos = {2.8f, 4.8f, 2.6f, 1.0f};

static WgpuContextPtr ctx;
static Camera3DPtr camera;
static ArcballPtr arcball;

// Alterna entre MSAA 4x/1x (tecla M) e Sombras Planares (tecla S)
static bool msaaEnabled = true;
static bool shadowsEnabled = true;

// Render targets para MSAA 4x e 1x
struct RenderTargets {
  uint32_t width = 0;
  uint32_t height = 0;
  WGPUTexture msaaColorTex = nullptr;
  WGPUTextureView msaaColorView = nullptr;
  WGPUTexture depthTex4x = nullptr;
  WGPUTextureView depthView4x = nullptr;
  WGPUTexture depthTex1x = nullptr;
  WGPUTextureView depthView1x = nullptr;

  void Release() {
    if (msaaColorView) wgpuTextureViewRelease(msaaColorView);
    if (msaaColorTex) {
      wgpuTextureDestroy(msaaColorTex);
      wgpuTextureRelease(msaaColorTex);
    }
    if (depthView4x) wgpuTextureViewRelease(depthView4x);
    if (depthTex4x) {
      wgpuTextureDestroy(depthTex4x);
      wgpuTextureRelease(depthTex4x);
    }
    if (depthView1x) wgpuTextureViewRelease(depthView1x);
    if (depthTex1x) {
      wgpuTextureDestroy(depthTex1x);
      wgpuTextureRelease(depthTex1x);
    }
    msaaColorView = nullptr;
    msaaColorTex = nullptr;
    depthView4x = nullptr;
    depthTex4x = nullptr;
    depthView1x = nullptr;
    depthTex1x = nullptr;
    width = height = 0;
  }

  void Ensure(WGPUDevice device, WGPUTextureFormat colorFormat, uint32_t w, uint32_t h) {
    if (w == width && h == height && msaaColorTex && depthTex4x && depthTex1x) return;
    Release();
    width = w;
    height = h;

    // Buffer de cor 4x MSAA
    WGPUTextureDescriptor colorDesc = {};
    colorDesc.usage = WGPUTextureUsage_RenderAttachment;
    colorDesc.dimension = WGPUTextureDimension_2D;
    colorDesc.size = {w, h, 1};
    colorDesc.format = colorFormat;
    colorDesc.mipLevelCount = 1;
    colorDesc.sampleCount = 4;
    msaaColorTex = wgpuDeviceCreateTexture(device, &colorDesc);
    msaaColorView = wgpuTextureCreateView(msaaColorTex, nullptr);

    // Buffer de profundidade + stencil 4x MSAA (Depth24PlusStencil8)
    WGPUTextureDescriptor d4Desc = {};
    d4Desc.usage = WGPUTextureUsage_RenderAttachment;
    d4Desc.dimension = WGPUTextureDimension_2D;
    d4Desc.size = {w, h, 1};
    d4Desc.format = WGPUTextureFormat_Depth24PlusStencil8;
    d4Desc.mipLevelCount = 1;
    d4Desc.sampleCount = 4;
    depthTex4x = wgpuDeviceCreateTexture(device, &d4Desc);
    depthView4x = wgpuTextureCreateView(depthTex4x, nullptr);

    // Buffer de profundidade + stencil 1x
    WGPUTextureDescriptor d1Desc = d4Desc;
    d1Desc.sampleCount = 1;
    depthTex1x = wgpuDeviceCreateTexture(device, &d1Desc);
    depthView1x = wgpuTextureCreateView(depthTex1x, nullptr);
  }
};

static RenderTargets targets;

struct PipelinePair {
  PipelinePtr msaa4x;
  PipelinePtr msaa1x;
  PipelinePtr Get(bool msaa) const { return msaa ? msaa4x : msaa1x; }
};

static PipelinePair pipSkybox, pipFloor, pipLit, pipEnv, pipShadow;
static NodePtr nodeSkybox, nodeFloor, nodeLitObjects, nodeEnvObjects;
static TransformPtr trfShadow;
static LuxorPtr luxor;

// Calcula matriz 4x4 de projecao de sombra planar sobre o plano (A, B, C, D)
// a partir da posicao da luz pontual L (equacao do plano: A*x + B*y + C*z + D = 0)
static Mat4 MakePlanarShadowMatrix(const Vec4& plane, const Vec4& light) {
  float dot = plane.x * light.x + plane.y * light.y + plane.z * light.z + plane.w * light.w;
  Mat4 m = {};
  Mat4Set(m, 0, 0, dot - light.x * plane.x);
  Mat4Set(m, 0, 1, -light.x * plane.y);
  Mat4Set(m, 0, 2, -light.x * plane.z);
  Mat4Set(m, 0, 3, -light.x * plane.w);

  Mat4Set(m, 1, 0, -light.y * plane.x);
  Mat4Set(m, 1, 1, dot - light.y * plane.y);
  Mat4Set(m, 1, 2, -light.y * plane.z);
  Mat4Set(m, 1, 3, -light.y * plane.w);

  Mat4Set(m, 2, 0, -light.z * plane.x);
  Mat4Set(m, 2, 1, -light.z * plane.y);
  Mat4Set(m, 2, 2, dot - light.z * plane.z);
  Mat4Set(m, 2, 3, -light.z * plane.w);

  Mat4Set(m, 3, 0, -light.w * plane.x);
  Mat4Set(m, 3, 1, -light.w * plane.y);
  Mat4Set(m, 3, 2, -light.w * plane.z);
  Mat4Set(m, 3, 3, dot - light.w * plane.w);
  return m;
}

static WGPUDepthStencilState MakeDepthStencilBase() {
  WGPUDepthStencilState ds = {};
  ds.format = WGPUTextureFormat_Depth24PlusStencil8;
  ds.depthWriteEnabled = WGPUOptionalBool_True;
  ds.depthCompare = WGPUCompareFunction_Less;
  ds.stencilFront = {WGPUCompareFunction_Always, WGPUStencilOperation_Keep,
                     WGPUStencilOperation_Keep, WGPUStencilOperation_Keep};
  ds.stencilBack = ds.stencilFront;
  ds.stencilReadMask = 0xFFFFFFFF;
  ds.stencilWriteMask = 0xFFFFFFFF;
  return ds;
}

static PipelinePair MakePipelinePair(ShaderPtr shader, PipelineDesc baseDesc) {
  WGPUMultisampleState ms4 = {};
  ms4.count = 4;
  ms4.mask = 0xFFFFFFFF;
  ms4.alphaToCoverageEnabled = false;

  WGPUMultisampleState ms1 = ms4;
  ms1.count = 1;

  baseDesc.multisample = ms4;
  PipelinePtr p4 = Pipeline::Make(shader, ctx->GetSurfaceFormat(), baseDesc);

  baseDesc.multisample = ms1;
  PipelinePtr p1 = Pipeline::Make(shader, ctx->GetSurfaceFormat(), baseDesc);

  return {p4, p1};
}

static void initialize(void) {
  WGPUDevice device = ctx->GetDevice();

  camera = Camera3D::Make(viewer_pos[0], viewer_pos[1], viewer_pos[2]);
  camera->SetCenter(0.0f, 0.8f, 0.0f);
  arcball = camera->CreateArcball();

  // Fonte de luz pontual em espaco de mundo
  PointLightPtr light = PointLight::Make(kLightPos.x, kLightPos.y, kLightPos.z, "world");
  light->SetAmbient(0.22f, 0.22f, 0.24f);
  light->SetDiffuse(1.0f, 0.98f, 0.95f);
  light->SetSpecular(1.0f, 1.0f, 1.0f);

  VertexBufferSpec coordBuf, normalBuf;
  coordBuf.arrayStride = 3 * 4;
  coordBuf.attributes.push_back({std::string("coord"), std::nullopt, WGPUVertexFormat_Float32x3, 0});
  normalBuf.arrayStride = 3 * 4;
  normalBuf.attributes.push_back({std::string("normal"), std::nullopt, WGPUVertexFormat_Float32x3, 0});

  // 1. Skybox shader & pipelines (sem escrita de profundidade)
  ShaderPtr shdSkybox = Shader::Make(device, "../shaders/ilum_frag/skybox_proj3.wgsl", nullptr, "world");
  shdSkybox->SetVertexBuffers({coordBuf});
  {
    PipelineDesc pdSky;
    WGPUPrimitiveState primSky = {};
    primSky.cullMode = WGPUCullMode_None;
    pdSky.primitive = primSky;
    pdSky.depthStencilMode = DepthStencilMode::Explicit;
    pdSky.depthStencil = MakeDepthStencilBase();
    pdSky.depthStencil.depthWriteEnabled = WGPUOptionalBool_False;
    pdSky.depthStencil.depthCompare = WGPUCompareFunction_Always;
    pipSkybox = MakePipelinePair(shdSkybox, pdSky);
  }

  // 2. Shader Phong principal
  ShaderPtr shdLit = Shader::Make(device, "../shaders/ilum_frag/lit_proj3.wgsl", light, "world");
  shdLit->SetVertexBuffers({coordBuf, normalBuf});

  // Pipeline do chao: grava stencil = 1 em toda a superficie do chao
  {
    PipelineDesc pdFloor;
    WGPUPrimitiveState primFloor = {};
    primFloor.cullMode = WGPUCullMode_Back;
    pdFloor.primitive = primFloor;
    pdFloor.depthStencilMode = DepthStencilMode::Explicit;
    pdFloor.depthStencil = MakeDepthStencilBase();
    pdFloor.depthStencil.stencilFront = {WGPUCompareFunction_Always, WGPUStencilOperation_Keep,
                                         WGPUStencilOperation_Keep, WGPUStencilOperation_Replace};
    pdFloor.depthStencil.stencilBack = pdFloor.depthStencil.stencilFront;
    pdFloor.stencilReference = 1;
    pipFloor = MakePipelinePair(shdLit, pdFloor);
  }

  // Pipeline dos objetos Phong: teste de profundidade normal, preserva stencil
  PipelineDesc pd;
  WGPUPrimitiveState prim = {};
  prim.cullMode = WGPUCullMode_Back;
  pd.primitive = prim;
  pd.depthStencilMode = DepthStencilMode::Explicit;
  pd.depthStencil = MakeDepthStencilBase();
  pipLit = MakePipelinePair(shdLit, pd);

  // 3. Shader de reflexao de ambiente (cubemap)
  ShaderPtr shdEnv = Shader::Make(device, "../shaders/ilum_frag/env_reflect_proj3.wgsl", light, "world");
  shdEnv->SetVertexBuffers({coordBuf, normalBuf});
  pipEnv = MakePipelinePair(shdEnv, pd);

  // 4. Shader de sombras planares (stencil == 1 -> zera stencil, alpha blend)
  ShaderPtr shdShadow = Shader::Make(device, "../shaders/ilum_frag/shadow_planar_proj3.wgsl", nullptr, "world");
  shdShadow->SetVertexBuffers({coordBuf});
  shdShadow->SetValue("shadow_color", Vec4{0.0f, 0.0f, 0.0f, 0.45f});
  {
    PipelineDesc pdShadow;
    WGPUPrimitiveState primShadow = {};
    primShadow.cullMode = WGPUCullMode_None;
    pdShadow.primitive = primShadow;

    pdShadow.depthStencilMode = DepthStencilMode::Explicit;
    pdShadow.depthStencil = MakeDepthStencilBase();
    pdShadow.depthStencil.depthWriteEnabled = WGPUOptionalBool_False;
    pdShadow.depthStencil.depthCompare = WGPUCompareFunction_LessEqual;
    pdShadow.depthStencil.depthBias = -2;
    pdShadow.depthStencil.depthBiasSlopeScale = -2.0f;
    pdShadow.depthStencil.stencilFront = {WGPUCompareFunction_Equal, WGPUStencilOperation_Keep,
                                          WGPUStencilOperation_Keep, WGPUStencilOperation_Zero};
    pdShadow.depthStencil.stencilBack = pdShadow.depthStencil.stencilFront;
    pdShadow.stencilReference = 1;

    WGPUBlendState blend = {};
    blend.color = {WGPUBlendOperation_Add, WGPUBlendFactor_SrcAlpha, WGPUBlendFactor_OneMinusSrcAlpha};
    blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
    pdShadow.blend = blend;

    pipShadow = MakePipelinePair(shdShadow, pdShadow);
  }

  // Textura cubemap e samplers (skybox + reflexao de ambiente)
  TexCubePtr skyTex = TexCube::Make(device, "sky_texture", "../images/skybox.jpg");
  SamplerPtr skySampler = Sampler::Make(device, "sky_sampler",
                                        WGPUAddressMode_ClampToEdge, WGPUAddressMode_ClampToEdge);
  TextureSetPtr skySet = TextureSet::Make({skyTex.get(), skySampler.get()});
  shdSkybox->AddTextureSet(skySet.get());

  TexCubePtr envTex = TexCube::Make(device, "env_texture", "../images/skybox.jpg");
  SamplerPtr envSampler = Sampler::Make(device, "env_sampler",
                                        WGPUAddressMode_ClampToEdge, WGPUAddressMode_ClampToEdge);
  TextureSetPtr envSet = TextureSet::Make({envTex.get(), envSampler.get()});
  shdEnv->AddTextureSet(envSet.get());

  // Geometrias basicas
  CubePtr cube = Cube::Make(device);
  SpherePtr sphere = Sphere::Make(device, 64, 64);
  SkyBoxPtr skybox = SkyBox::Make(device);

  // Materiais Phong
  PhongMaterialPtr matFloor = PhongMaterial::Make(0.45f, 0.48f, 0.52f);
  matFloor->SetSpecular(0.2f, 0.2f, 0.2f);
  matFloor->SetShininess(16.0f);

  PhongMaterialPtr matCube = PhongMaterial::Make(0.15f, 0.55f, 0.78f);
  matCube->SetSpecular(0.7f, 0.8f, 0.9f);
  matCube->SetShininess(32.0f);

  PhongMaterialPtr matGoldSphere = PhongMaterial::Make(0.95f, 0.68f, 0.15f);
  matGoldSphere->SetSpecular(1.0f, 0.95f, 0.7f);
  matGoldSphere->SetShininess(64.0f);

  PhongMaterialPtr matPedestal = PhongMaterial::Make(0.28f, 0.30f, 0.36f);
  matPedestal->SetSpecular(0.4f, 0.4f, 0.4f);
  matPedestal->SetShininess(24.0f);

  PhongMaterialPtr matChrome = PhongMaterial::Make(0.92f, 0.94f, 0.98f);
  matChrome->SetSpecular(1.0f, 1.0f, 1.0f);
  matChrome->SetShininess(128.0f);

  shdLit->AddMaterial(matFloor.get());
  shdLit->AddMaterial(matCube.get());
  shdLit->AddMaterial(matGoldSphere.get());
  shdLit->AddMaterial(matPedestal.get());
  shdEnv->AddMaterial(matChrome.get());

  nodeSkybox = Node::Make(SkyBoxTransform::Make(), {skySet}, {skybox});

  // Chao plano com face superior exatamente em y = 0.0
  TransformPtr trfFloor = Transform::Make();
  trfFloor->Translate(0.0f, -0.1f, 0.0f);
  trfFloor->Scale(8.0f, 0.1f, 8.0f);
  // Chao separado dos demais objetos para gravar stencil = 1
  nodeFloor = Node::Make(trfFloor, {matFloor}, {cube});

  // Cubo azul apoiado no chao
  TransformPtr trfCube = Transform::Make();
  trfCube->Translate(1.3f, 0.0f, -0.7f);
  trfCube->Rotate(25.0f, 0.0f, 1.0f, 0.0f);
  trfCube->Scale(0.75f, 0.75f, 0.75f);
  NodePtr nodeCube = Node::Make(trfCube, {matCube}, {cube});

  // Esfera dourada apoiada sobre o cubo
  TransformPtr trfGoldSphere = Transform::Make();
  trfGoldSphere->Translate(1.3f, 0.75f + 0.32f, -0.7f);
  trfGoldSphere->Scale(0.32f, 0.32f, 0.32f);
  NodePtr nodeGoldSphere = Node::Make(trfGoldSphere, {matGoldSphere}, {sphere});

  // Pedestal para a futura esfera refletiva
  TransformPtr trfPedestal = Transform::Make();
  trfPedestal->Translate(0.75f, 0.0f, 1.15f);
  trfPedestal->Scale(0.65f, 0.25f, 0.65f);
  NodePtr nodePedestal = Node::Make(trfPedestal, {matPedestal}, {cube});

  // Luminaria Luxor posicionada sobre o chao (y = 0.0), iniciando abaixada
  luxor = Luxor::Make(device);
  for (const PhongMaterialPtr& m : luxor->GetMaterials()) {
    shdLit->AddMaterial(m.get());
  }
  luxor->GetEngine()->StandDown();
  luxor->GetEngine()->Update(1.0f);

  TransformPtr trfLuxorPlacement = Transform::Make();
  trfLuxorPlacement->Translate(-0.9f, 0.0f, 0.3f);
  trfLuxorPlacement->Rotate(30.0f, 0.0f, 1.0f, 0.0f);
  trfLuxorPlacement->Scale(0.03f, 0.03f, 0.03f);
  NodePtr nodeLuxor = Node::Make(trfLuxorPlacement, {luxor->GetNode()});

  nodeLitObjects = Node::Make({nodeCube, nodeGoldSphere, nodePedestal, nodeLuxor});

  // Esferas cromadas com reflexao de ambiente (cubemap)
  TransformPtr trfChromeMain = Transform::Make();
  trfChromeMain->Translate(0.75f, 0.25f + 0.45f, 1.15f);
  trfChromeMain->Scale(0.45f, 0.45f, 0.45f);
  NodePtr nodeChromeMain = Node::Make(trfChromeMain, {matChrome, envSet}, {sphere});

  TransformPtr trfChromeSmall = Transform::Make();
  trfChromeSmall->Translate(-1.65f, 0.35f, -1.15f);
  trfChromeSmall->Scale(0.35f, 0.35f, 0.35f);
  NodePtr nodeChromeSmall = Node::Make(trfChromeSmall, {matChrome, envSet}, {sphere});

  nodeEnvObjects = Node::Make({nodeChromeMain, nodeChromeSmall});

  // Projecao planar sobre o plano y = 0.002 (logo acima do chao em y = 0.0)
  trfShadow = Transform::Make();
  trfShadow->MultMatrix(MakePlanarShadowMatrix(Vec4{0.0f, 1.0f, 0.0f, -0.002f}, kLightPos));

  printf("\n=== Projeto 3: Controles ===\n");
  printf("  Mouse (arraste): Orbitar camera (Arcball)\n");
  printf("  [B] ou [Espaco]: Luminaria - Saltar a la bailarina (nova animacao)\n");
  printf("  [1] / [2]      : Luminaria - Abaixar / Levantar\n");
  printf("  [3] / [4]      : Luminaria - Pular para frente / tras\n");
  printf("  [A] / [D]      : Luminaria - Girar cupula\n");
  printf("  [M]            : Alternar MSAA (4x / 1x)\n");
  printf("  [S]            : Alternar Sombras Planares (Stencil Buffer)\n");
  printf("  [Q]            : Sair\n\n");
  fflush(stdout);
}

static void display() {
  WGPUSurfaceTexture surfaceTex = ctx->GetCurrentTexture();
  if (surfaceTex.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
      surfaceTex.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal)
    return;

  uint32_t w = wgpuTextureGetWidth(surfaceTex.texture);
  uint32_t h = wgpuTextureGetHeight(surfaceTex.texture);
  WGPUDevice device = ctx->GetDevice();
  targets.Ensure(device, ctx->GetSurfaceFormat(), w, h);

  WGPUTextureView surfaceView = wgpuTextureCreateView(surfaceTex.texture, nullptr);

  WGPURenderPassColorAttachment colorAtt = {};
  colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
  colorAtt.loadOp = WGPULoadOp_Clear;
  colorAtt.clearValue = {0.15, 0.18, 0.24, 1.0};
  if (msaaEnabled) {
    colorAtt.view = targets.msaaColorView;
    colorAtt.resolveTarget = surfaceView;
    colorAtt.storeOp = WGPUStoreOp_Discard;
  } else {
    colorAtt.view = surfaceView;
    colorAtt.resolveTarget = nullptr;
    colorAtt.storeOp = WGPUStoreOp_Store;
  }

  WGPURenderPassDepthStencilAttachment depthAtt = {};
  depthAtt.view = msaaEnabled ? targets.depthView4x : targets.depthView1x;
  depthAtt.depthClearValue = 1.0f;
  depthAtt.depthLoadOp = WGPULoadOp_Clear;
  depthAtt.depthStoreOp = WGPUStoreOp_Store;
  depthAtt.stencilClearValue = 0;
  depthAtt.stencilLoadOp = WGPULoadOp_Clear;
  depthAtt.stencilStoreOp = WGPUStoreOp_Store;

  WGPURenderPassDescriptor passDesc = {};
  passDesc.colorAttachmentCount = 1;
  passDesc.colorAttachments = &colorAtt;
  passDesc.depthStencilAttachment = &depthAtt;

  WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, nullptr);
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &passDesc);

  StatePtr st = State::Make(camera, device, pass, {(int)w, (int)h});

  // 1. Skybox (sem escrita de profundidade)
  pipSkybox.Get(msaaEnabled)->Load(st);
  nodeSkybox->Render(st);
  pipSkybox.Get(msaaEnabled)->Unload(st);

  // 2. Chao (grava stencil = 1)
  pipFloor.Get(msaaEnabled)->Load(st);
  nodeFloor->Render(st);
  pipFloor.Get(msaaEnabled)->Unload(st);

  // 3. Objetos Phong (cubos, esfera dourada, luminaria)
  pipLit.Get(msaaEnabled)->Load(st);
  nodeLitObjects->Render(st);
  pipLit.Get(msaaEnabled)->Unload(st);

  // 4. Esferas com reflexao de ambiente (cubemap)
  pipEnv.Get(msaaEnabled)->Load(st);
  nodeEnvObjects->Render(st);
  pipEnv.Get(msaaEnabled)->Unload(st);

  // 5. Sombras planares com Stencil Buffer (stencil == 1 -> zera stencil)
  if (shadowsEnabled) {
    pipShadow.Get(msaaEnabled)->Load(st);
    trfShadow->Load(st);
    nodeLitObjects->Render(st);
    nodeEnvObjects->Render(st);
    trfShadow->Unload(st);
    pipShadow.Get(msaaEnabled)->Unload(st);
  }

  for (const ShaderPtr& shd : st->GetMatrixShaders())
    shd->FlushMatrices();

  wgpuRenderPassEncoderEnd(pass);
  wgpuRenderPassEncoderRelease(pass);
  wgpuTextureViewRelease(surfaceView);

  WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
  wgpuCommandEncoderRelease(encoder);
  WGPUQueue queue = wgpuDeviceGetQueue(device);
  wgpuQueueSubmit(queue, 1, &cmd);
  wgpuQueueRelease(queue);
  wgpuCommandBufferRelease(cmd);

  ctx->Present();
  wgpuTextureRelease(surfaceTex.texture);
}

static void error(int code, const char* msg) {
  printf("GLFW error %d: %s\n", code, msg);
  glfwTerminate();
  exit(0);
}

static void resize(GLFWwindow* win, int width, int height) {
  (void)win;
  if (width > 0 && height > 0) ctx->Configure(width, height);
}

static void cursorpos(GLFWwindow* win, double x, double y) {
  int wn_w, wn_h, fb_w, fb_h;
  glfwGetWindowSize(win, &wn_w, &wn_h);
  glfwGetFramebufferSize(win, &fb_w, &fb_h);
  x = x * fb_w / wn_w;
  y = (wn_h - y) * fb_h / wn_h;
  arcball->AccumulateMouseMotion((float)x, (float)y, (float)fb_w, (float)fb_h);
}

static void cursorinit(GLFWwindow* win, double x, double y) {
  int wn_w, wn_h, fb_w, fb_h;
  glfwGetWindowSize(win, &wn_w, &wn_h);
  glfwGetFramebufferSize(win, &fb_w, &fb_h);
  x = x * fb_w / wn_w;
  y = (wn_h - y) * fb_h / wn_h;
  arcball->InitMouseMotion((float)x, (float)y);
  glfwSetCursorPosCallback(win, cursorpos);
}

static void mousebutton(GLFWwindow* win, int button, int action, int mods) {
  (void)button;
  (void)mods;
  if (action == GLFW_PRESS)
    glfwSetCursorPosCallback(win, cursorinit);
  else
    glfwSetCursorPosCallback(win, nullptr);
}

static void keyboard(GLFWwindow* win, int key, int scancode, int action, int mods) {
  (void)scancode;
  (void)mods;
  if (action != GLFW_PRESS && action != GLFW_REPEAT) return;

  if (key == GLFW_KEY_Q && action == GLFW_PRESS) {
    glfwSetWindowShouldClose(win, GLFW_TRUE);
  } else if (key == GLFW_KEY_M && action == GLFW_PRESS) {
    msaaEnabled = !msaaEnabled;
    printf("MSAA: %s\n", msaaEnabled ? "4x" : "1x (desligado)");
    fflush(stdout);
  } else if (key == GLFW_KEY_S && action == GLFW_PRESS) {
    shadowsEnabled = !shadowsEnabled;
    printf("Sombras Planares (Stencil): %s\n", shadowsEnabled ? "ON" : "OFF");
    fflush(stdout);
  } else if (key == GLFW_KEY_1 && action == GLFW_PRESS) {
    luxor->GetEngine()->StandDown();
  } else if (key == GLFW_KEY_2 && action == GLFW_PRESS) {
    luxor->GetEngine()->StandUp();
  } else if (key == GLFW_KEY_3 && action == GLFW_PRESS) {
    luxor->GetEngine()->JumpForward();
  } else if (key == GLFW_KEY_4 && action == GLFW_PRESS) {
    luxor->GetEngine()->JumpBackward();
  } else if ((key == GLFW_KEY_B || key == GLFW_KEY_SPACE) && action == GLFW_PRESS) {
    luxor->GetEngine()->JumpBallet();
  } else if (key == GLFW_KEY_A || key == GLFW_KEY_LEFT) {
    luxor->GetEngine()->TurnHead(5.0f);
  } else if (key == GLFW_KEY_D || key == GLFW_KEY_RIGHT) {
    luxor->GetEngine()->TurnHead(-5.0f);
  }
}

int main() {
  glfwInit();
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
#ifdef __APPLE__
  glfwWindowHint(GLFW_COCOA_RETINA_FRAMEBUFFER, GLFW_TRUE);
#endif
  glfwSetErrorCallback(error);

  GLFWwindow* win = glfwCreateWindow(960, 720, "INF1761 - Projeto 3", nullptr, nullptr);
  assert(win);
  glfwSetFramebufferSizeCallback(win, resize);
  glfwSetMouseButtonCallback(win, mousebutton);
  glfwSetKeyCallback(win, keyboard);

  int fbw, fbh;
  glfwGetFramebufferSize(win, &fbw, &fbh);
  ctx = WgpuContext::Make(win, fbw, fbh);

  initialize();

  double lastTime = glfwGetTime();
  double fpsTimer = lastTime;
  int frameCount = 0;

  while (!glfwWindowShouldClose(win)) {
    double now = glfwGetTime();
    float dt = (float)(now - lastTime);
    lastTime = now;

    luxor->GetEngine()->Update(dt);
    display();
    glfwPollEvents();

    frameCount++;
    if (now - fpsTimer >= 0.5) {
      double elapsed = now - fpsTimer;
      double fps = frameCount / elapsed;
      double ms = (elapsed * 1000.0) / frameCount;
      char title[128];
      snprintf(title, sizeof(title),
               "INF1761 - Projeto 3 | MSAA: %s | Sombras: %s | %.1f FPS (%.2f ms)",
               msaaEnabled ? "4x" : "1x", shadowsEnabled ? "ON" : "OFF", fps, ms);
      glfwSetWindowTitle(win, title);
      frameCount = 0;
      fpsTimer = now;
    }
  }

  targets.Release();
  pipSkybox = pipFloor = pipLit = pipEnv = pipShadow = {};
  nodeSkybox = nodeFloor = nodeLitObjects = nodeEnvObjects = nullptr;
  trfShadow = nullptr;
  luxor = nullptr;
  ctx = nullptr;

  glfwDestroyWindow(win);
  glfwTerminate();
  return 0;
}
