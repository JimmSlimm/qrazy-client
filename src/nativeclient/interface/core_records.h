/* core_records.h: the versioned record interface between the core and a frozen client (research/FROZEN-CLIENT-PLAN.md step 1, render-core/NATIVE-CLIENT.md section 12.3).
   A stream is a run of records, each [type u16][version u16][size u32][payload: size bytes], little-endian, packed (no padding between records; payload alignment is not guaranteed,
   readers copy fields out byte-wise). A reader skips a record whose type or version it does not know by its size and stops at a record that would run past the end of the stream.
   These two functions are the only exports of this header and never change; new features are new record types or versions, not new exports. The client needs both: it does not load a
   core without them. Numbers 8, 31 and 32 were used while this was being built and are not reused. */
#ifndef CORE_RECORDS_H
#define CORE_RECORDS_H
#include <stdint.h>

#define CORE_RECORD_HEADER 8u

/* Record types. A type's payload layout is fixed per version; a changed layout is a new version, never an edit. */
enum {
  CR_CAPABILITY = 1,      /* client -> core, in core_capabilities: v1 payload = [type u16][max version u16] per supported record type (no record of its own type needed) */
  CR_TIMER_STATUS = 2,    /* client -> core, in core_frame: v1 payload = UTF-8 status line (READY, CHECKPOINT 2 / 5 ...), at most 127 bytes kept; empty = none */
  CR_GPU_FRAME = 3,       /* client -> core, once per rendered frame: v1 [executor frame u32: 0 = a fresh executor (no core resources exist)][screen w u16][screen h u16] */
  CR_GPU_READBACK = 4,    /* client -> core: v1 [image u32][w u16][h u16][w*h*4 bytes RGBA8], the answer to a CR_GPU_READ of the previous frame (at most 64 x 64) */
  CR_LOG = 5,             /* core -> client: v1 UTF-8 line the client writes to its log as "core: <line>" */
  CR_POST_INPUT = 6,      /* client -> core, in the executor's per-frame core_frame, only on frames the client draws its scene into an offscreen image (step 3):
                             v1 [scene w u16][scene h u16][gamma f32][contrast f32][ambient occlusion percent u8][high graphics u8]
                             [scene depth u8: 0 one-sample depth to move to the read layout and back, 1 multisampled depth (same), 2 one-sample depth already in the read layout]
                             Raw setting values: the core decides the post passes from them (CR_GPU_PHASE records); the client runs its own post pass when none arrive. */
  CR_VIEW_INPUT = 7,      /* client -> core, in the executor's per-frame core_frame, only on frames whose live camera is known before the exchange (step 3):
                             v1 [switches u8: bit0 r_fastSky, bit1 r_volumeFog, bit2 r_sortTranslucent, bit3 r_mirrors][screen w u16][screen h u16][fovY f64]
                             [core near clip f64][core far clip f64][map bounds f64 x6: lo xyz, hi xyz; all 0 = no map]. Raw values; the core answers CR_FRAME_VIEW. */
  CR_GRAPHICS_EVENT = 10, /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 3, high graphics notices): v1 [event u8: 1 preparing surfaces, 2 relief active, 3 relief active without screen
                             reflections, 4 off: no eligible surfaces, 5 off: see the client log, 6 glow active without relief, 7 no relief, preparing glow]. The core answers CR_NOTICE with the words. */
  CR_BULK_REQUEST = 9,    /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 3, bulk pull of load-time data that is too big for the record queue):
                             v1 [what u8][arg u32][dst address u64][capacity u64]. The core writes straight into the client's memory at dst (same process) and answers CR_BULK_RESULT
                             in that call. what: 0 = world mesh sizes (no dst needed), 1 = the packed world vertex buffer (layout = render-core/world_vertex.hpp, billboard vertices after the plain ones),
                             2 = the world index buffer (u32), 3 = the batch table (per batch [vertex offset i32][billboard vertex offset i32, -1 none]). A core without the hook answers status 1. */

  CR_SCENE_REQUEST = 11,  /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 3, scene drawing): v1 [op u8: SC_OP_*][the op's input struct, its bytes]. The core answers
                             CR_SCENE_TABLES in that call. See "Scene tables" below. SC_OP_DERIVE may be sent from a worker thread, every other op from the render thread only. */

  /* ---- Generic GPU executor (research/FROZEN-CLIENT-PLAN.md step 2, render-core/NATIVE-CLIENT.md 12.3 items 1-3). core -> client, out of core_frame.
     Every enum-valued field is the RAW Vulkan value (VkFormat, VkImageUsageFlags, VkPrimitiveTopology, VkCullModeFlags, VkFrontFace, VkCompareOp, VkFilter,
     VkSamplerMipmapMode, VkSamplerAddressMode, VkDescriptorType, VkShaderStageFlags, VkAttachmentLoadOp/StoreOp, VkSampleCountFlagBits, VkVertexInputRate),
     so a new format or mode needs no client release. Ids are core-chosen u32, per kind, 0 = none. Resource records arrive before the passes that use them;
     the client builds resources when they arrive (never inside a pass). An id redefined replaces the old object. */
  CR_HUD_EVENT = 12,      /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 5): v1 [op u8: CR_HUD_OP_*][the op's fields]: something the HUD shows or its layout changed. Sent on change only */
  CR_HUD_FRAME = 13,      /* client -> core, same call, last record: v1 = CrHudFacts, this frame's raw facts. A shorter payload = zeros behind it, a longer one is cut (the struct only grows). Answered by one CR_HUD_LIST */
  CR_POINTER = 14,        /* client -> core, same call, before CR_HUD_FRAME, in the order they happened (step 5): v1 [event u8: CR_POINTER_*][button u8: 0 left, 1 right, 2 middle, 3 + = others][mods u8: 1 shift, 2 ctrl, 4 alt]
                             [0 u8][x f32][y f32: framebuffer pixels][wheel f32: notches, + = away from the user][time f64: ms on the clock of CrHudFacts.nowMs]. What it hit is the core's to say: CR_UI_ACTION */
  CR_SOUND_INPUT = 15,    /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 6): v1 [op u8: CR_SOUND_OP_*][the op's fields]. See "Sounds" below. CR_SOUND_OP_RENDER may be sent from a
                             worker thread, every other op from the thread that calls the session functions only; never from the audio callback */
  CR_HUB_INPUT = 41,      /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 7): v1 = CrHubIn, one op (CR_HUB_OP_*). Answered by one CR_HUB_LIST. From the thread that owns the core only */
  CR_PAGE_INPUT = 43,     /* client -> core, same kind of call (step 7): v1 [address u64][length u32]: a message of the page, JSON. Answered by one CR_PAGE_PLAN. Keeps nothing of the match: a client whose
                             page thread does not own the core sends it to a library instance that thread owns */
  /* 45 to 48 were used by builds that were never released: not to be given out again */
  CR_TEXT_INPUT = 49,     /* client -> core, in a core_frame call WITHOUT CR_GPU_FRAME (step 8): v1 [op u8: CR_TEXT_OP_*][the op's fields]: the keyboard for the text field of a match (chat, team chat, console).
                             Answered by CR_TEXT_EVENTs in order, then one CR_TEXT_STATE. From the thread that owns the core only. The game's own keys go through qc_in_key, never here */
  CR_GPU_BLOB = 16,       /* v1 [blob u32][total u32][offset u32][bytes]: a chunk of a byte blob (SPIR-V, upload data); a blob is complete when total bytes have arrived */
  CR_GPU_IMAGE = 17,      /* v1 [id u32][format u32][type u8: 0 2D, 1 cube, 2 2D array][samples u8][mips u8][usage u32][w u16][h u16][layers u16]
                             [size mode u8: 0 = w,h in pixels, 1 = w,h are 1/256ths of the screen size (rebuilt by the client on resize)] */
  CR_GPU_SAMPLER = 18,    /* v1 [id u32][mag u8][min u8][mipmap u8][address u8][compare u8: 0xFF = no compare][max lod f32] */
  CR_GPU_BUFFER = 19,     /* v1 [id u32][usage u32][size u32] */
  CR_GPU_UPLOAD = 20,     /* v1 [kind u8: 0 buffer, 1 image][id u32][blob u32][where u32: buffer byte offset | image (mip | layer << 8)]; the whole blob, tightly packed */
  CR_GPU_SHADER = 21,     /* v1 [id u32][stage u32][blob u32]: a shader module from a SPIR-V blob */
  CR_GPU_PIPELINE = 22,   /* v1 [id u32][kind u8: 0 graphics, 1 compute][shader0 u32: vertex or compute][shader1 u32: fragment, 0 none][topology u8][cull u8][front face u8]
                             [blend u8: 0 off, 1 alpha, 2 additive, 3 premultiplied][depth compare u8: 0xFF = no depth test][depth write u8][samples u8][resolve u8]
                             [colour count u8][colour formats u32 * n][depth format u32: 0 none][push bytes u16]
                             [binding count u8]{binding u8, descriptor type u8, stages u8}[vertex binding count u8]{stride u16, input rate u8}
                             [attribute count u8]{location u8, binding u8, format u32, offset u16}. Bindings are set 0. */
  CR_GPU_PASS = 23,       /* v1 [colour count u8]{image u32, load u8, store u8, clear f32 x4}[depth image u32][depth load u8][depth store u8][clear depth f32]
                             [resolve count u8]{image u32 per colour target}. Starts a render pass; the draws until CR_GPU_PASS_END go into it. */
  CR_GPU_DRAW = 24,       /* v1 [pipeline u32][bind count u8]{binding u8, kind u8: 0 sampled image, 1 buffer, 2 storage image; id u32; sampler u32}
                             [vertex buffer count u8]{buffer u32}[index buffer u32][index type u8: 0 u16, 1 u32][mode u8: 0 direct, 1 indirect]
                             [count u32][instances u32][first u32][vertex offset i32][indirect buffer u32][indirect offset u32][push bytes u16][push bytes].
                             A fullscreen pass is count 3, no vertex buffer. */
  CR_GPU_PASS_END = 25,   /* v1 empty */
  CR_GPU_DISPATCH = 26,   /* v1 [pipeline u32][bind count u8]{as CR_GPU_DRAW}[x u32][y u32][z u32][push bytes u16][push bytes]; outside a render pass */
  CR_GPU_READ = 27,       /* v1 [image u32]: copy this RGBA8 image (single sample, at most 64 x 64) back; the client answers with CR_GPU_READBACK next frame */
  CR_GPU_FREE = 28,       /* v1 [kind u8: 0 image, 1 buffer, 2 sampler, 3 shader, 4 pipeline, 5 blob][id u32] */
  CR_GPU_PHASE = 29,      /* v1 [phase u8: 1 = after the scene; 2 = inside the scene pass (step 3, see CR_GPU_SCENE_KEY): its records end at the next CR_GPU_PHASE or the end of the output; phase 2 comes before phase 1]. The records after it in the same core_frame output run in that phase: for 1, after the client drew the scene,
                             with the client's images by the reserved ids below and the client's screen pass as CR_GPU_SCREEN (step 3, post passes). A client announcing it
                             also takes image size mode 2 and the CR_GPU_FORMAT_SCREEN pipeline colour format. */
  CR_FRAME_VIEW = 30,     /* core -> client, the answer to this core_frame's CR_VIEW_INPUT (never queued, room reserved before the drain): v1 [screen w u16][screen h u16][fovY f64]
                             (what it was made for: the client uses it only when they equal this frame's) [near f64][far f64][projection f64 x16, column-major]
                             [plan flags u32: the frame plan's PlanIn.flags][sorted u8: rc_world_set_sorted value][patch count u8]{pass block byte offset u16, value f32}
                             (written into every pass block after the core's own block: the pass switches) */
  CR_BULK_RESULT = 33,    /* core -> client, the answer to CR_BULK_REQUEST: v1 [what u8][status u8: 0 ok, 1 unavailable (no hook / no world), 2 destination too small][bytes u64]
                             [a u64][b u64]. what 0: bytes = vertex bytes, a = index bytes, b = batch count. what 1..3: bytes written (a, b = 0). */
  CR_NOTICE = 34,         /* core -> client, the answer to CR_GRAPHICS_EVENT: v1 [event u8][UTF-8 text the client shows as the graphics notice] */
  CR_SCENE_TABLES = 36,   /* core -> client, the answer to CR_SCENE_REQUEST: v1 [op u8][status u8: 0 ok, 1 unavailable (no hook / no world), 2 refused (the reason is in SC_HEAD)][table count u8]
                             {kind u8: SC_*, stride u16, count u32, address u64}: tables of plain rows in the core's memory, read by address (same process) and stepped by stride, so a row may
                             grow at its end. Load tables (SC_OP_WORLD / GROUP / READY) stay valid until that group is built or retired again, frame tables until the next SC_OP_FRAME, the
                             minimap's until the next SC_OP_MINIMAP. The frame ops allocate nothing. */
  CR_HUD_LIST = 37,       /* core -> client, the answer to CR_HUD_FRAME and to CR_HUD_OP_RESET (step 5): v1 = CrHudAnswer. Only for a client that announced it */
  CR_UI_ACTION = 38,      /* core -> client, the answer to a CR_POINTER (step 5): v1 [what u8: 1 = the page's click: [element u32][index i32]; 2 = open a web address: [UTF-8]];
                             v2 (only for a client that announced version 2, which also leaves a replay's pointer to the core: send it all of it) [3 = the page's click with a value: [element u32][index i32][value f64]] */
  CR_SOUND_LIST = 39,     /* core -> client, the answer to CR_SOUND_OP_OPEN and CR_SOUND_OP_FRAME (step 6): v1 = CrSoundAnswer. Only for a client that announced it */
  CR_SOUND_PCM = 40,      /* core -> client, the answer to CR_SOUND_OP_RENDER (step 6): v1 [status u8: 0 ok, 1 unavailable, 2 the destination is too small][frames u32: written, or needed with status 2]
                             [rate u32: the samples' own rate, not always the asked one] */
  CR_HUB_LIST = 42,       /* core -> client, the answer to CR_HUB_INPUT (step 7): v1 = CrHubAnswer. Only for a client that announced it */
  CR_PAGE_PLAN = 44,      /* core -> client, the answer to CR_PAGE_INPUT (step 7): v1 = CrPageAnswer. Only for a client that announced it */
  CR_TEXT_STATE = 50,     /* core -> client, the answer to CR_TEXT_INPUT (step 8): v1 = CrTextAnswer. Only for a client that announced it */
  CR_TEXT_EVENT = 51,     /* core -> client, same answer (step 8): v1 [type u32: TF_EV_* (text_api.h)][a u32][b u32][bytes]. TF_EV_PASTE_REQUEST is answered with CR_TEXT_OP_PASTE */
  CR_GPU_SCENE_KEY = 35   /* core -> client, in the in-scene phase (CR_GPU_PHASE 2), before each CR_GPU_DRAW: v1 [phase u8: 0 sky, 1 opaque, 2 transparent][depth key f64]. The draw is recorded by
                             the client INSIDE its main scene pass, merged into the frame's own draw list: after every entry of an earlier phase, and in the transparent phase before the first
                             entry whose depth key is smaller (the list is sorted far to near by the same key, FrameEntry.depthKey); equal keys: after the entry. Pipelines of this phase use colour
                             format CR_GPU_FORMAT_SCENE. Draws bind only their own set 0; the client rebinds its own state afterwards. Main view only (not mirrors, portals, the minimap). */
};
/* Step 3 (CR_GPU_PHASE): reserved image ids naming the client's own images in phase-1 passes and binds (never sent in CR_GPU_IMAGE / CR_GPU_FREE), and the screen target. */
#define CR_GPU_SCENE_COLOUR 0xFFFFFF01u   /* the scene's one-sample colour image (sampled) */
#define CR_GPU_SCENE_DEPTH  0xFFFFFF02u   /* the scene's depth (sampled; multisampled when CR_POST_INPUT said so); the client restores its layout after the phase */
#define CR_GPU_SCREEN       0xFFFFFF03u   /* pass colour target: the client's screen pass (swapchain + its depth, cleared); the client draws its HUD in it after the core's draws */
#define CR_GPU_FORMAT_SCREEN 0xFFFFFFFFu  /* CR_GPU_PIPELINE colour format: a pipeline for the client's screen pass (one sample) */
#define CR_GPU_FORMAT_SCENE 0xFFFFFFFEu   /* CR_GPU_PIPELINE colour format: a pipeline for the client's main scene pass (its sample count at the time; rebuilt by the client when the pass changes) */
/* CR_GPU_IMAGE size mode 2: w,h are 1/256ths of the scene size of the last CR_POST_INPUT, rounded up (rebuilt by the client when the scene size changes). */

/* ---- Scene tables (CR_SCENE_REQUEST / CR_SCENE_TABLES, step 3): everything a client needs to draw the core's scene: resources once at load (a "group": 0 = the map, 1 = bloom, 2 = relief,
   later groups = objects), then per frame a list of passes and rows. The client decides nothing: it creates what the rows name, binds and draws. Enum-valued fields are raw Vulkan values.
   Ids are (group << 24) | (index + 1) inside the kind's table; 0 = none; group 0xFF = the client's own objects (SC_HOST_*). A program layout SC_LAYOUT_SCENE has three descriptor sets:
   0 = the pass slot's blocks (binding 0 pass, 1 light), 1 = the draw block (dynamic offset), 2 = the program's bindings; SC_LAYOUT_OWN has the bindings as set 0. */
enum { SC_OP_QUESTIONS = 0, SC_OP_WORLD = 1, SC_OP_READY = 2, SC_OP_FRAME = 3, SC_OP_MINIMAP = 4, SC_OP_GROUP = 5, SC_OP_STEP = 6, SC_OP_DERIVE = 7,
       SC_OP_OBJECT = 8 /* ScObjectIn: step 4 */, SC_OP_RUNWAY = 9 /* ScWorldIn: the world tables of a scene without a map (its frames, blocks and fog come from the core too) */ };
enum { SC_HEAD = 1, SC_TEXT = 2, SC_IMAGE = 3, SC_SAMPLER = 4, SC_PROGRAM = 5, SC_ATTR = 6, SC_BINDING = 7, SC_SET = 8, SC_WRITE = 9, SC_PIPELINE = 10, SC_BUFFER = 11, SC_TARGET = 12,
       SC_PASS = 13, SC_ROW = 14, SC_STATE = 15, SC_QUESTION = 16,
       SC_SPIRV = 17, SC_OBJECT = 18, SC_REDO = 19, SC_KINDS = 20 };
#define SC_GROUPS 4u
#define SC_OBJECTS 3u   /* the objects' group: built once after the map (group 0), lives as long as it; its tables only grow, and SC_REDO rows name the image / set rows that were replaced */
#define SC_ID(group, index) (((uint32_t)(group) << 24) | ((uint32_t)(index) + 1u))
#define SC_HOST_PASS_BLOCKS 0xFF000001u    /* buffers of the client: pass blocks, light blocks, draw blocks (mapped, the core writes them), the world's vertices and indices (CR_BULK_REQUEST) */
#define SC_HOST_LIGHT_BLOCKS 0xFF000002u
#define SC_HOST_DRAW_BLOCKS 0xFF000003u
#define SC_HOST_WORLD_VERTICES 0xFF000004u
#define SC_HOST_WORLD_INDICES 0xFF000005u
#define SC_TARGET_MAIN 0u                  /* the client's main scene pass (its sample count); the client's HUD goes in at its end */
#define SC_TARGET_MINIMAP 0xFF000001u      /* the minimap's box inside the client's screen pass (one sample) */
typedef struct ScHead {      /* one row, in every answer */
  uint32_t wanted;           /* bit per group: the client should build it now (SC_OP_GROUP) */
  uint32_t stale;            /* bit per group: the client should retire it (then SC_OP_READY with SC_RETIRED) */
  uint32_t notice;           /* CR_GRAPHICS_EVENT number to show, 0 = none */
  uint32_t drawsUsed;        /* draw block slots the frame's rows use (the client's own blocks may follow) */
  uint32_t more;             /* SC_OP_STEP: 1 = call again */
  uint32_t passes;           /* world passes planned (statistics) */
  uint32_t reasonOffset, reasonLen;   /* SC_TEXT: why a group is refused */
} ScHead;
enum { SC_IMAGE_SOLID = 0, SC_IMAGE_FILE = 1, SC_IMAGE_PIXELS = 2, SC_IMAGE_TARGET = 3, SC_IMAGE_DERIVED = 4, SC_IMAGE_ENCODED = 5 /* PNG / JPEG bytes at `address`, `recipe` = their length; not decodable = `fill` */ };
enum { SC_IMAGE_SRGB = 1, SC_IMAGE_FLIP = 2, SC_IMAGE_PICMIP = 4 };
typedef struct ScImage {     /* sampled images have a full mip chain, except render targets (one level) */
  uint32_t id, source;       /* solid: one texel `fill`; file: an archive image by name (missing = `fill`); pixels: w x h RGBA8 at `address`; target: a render target; derived: `from`'s file pixels through SC_OP_DERIVE */
  uint32_t flags;            /* sRGB texels, rows bottom-up, r_picmip applies */
  uint32_t format, usage;    /* render targets */
  uint32_t w, h, nameOffset, nameLen, from, fill /* R | G << 8 | B << 16 | A << 24 */, recipe /* derived: the core's own number */;
  uint64_t address;
} ScImage;
typedef struct ScSampler { uint32_t id, mag, min, mipmap, address; float anisotropy /* 0 = off */, maxLod; } ScSampler;
enum { SC_LAYOUT_SCENE = 0, SC_LAYOUT_OWN = 1 };
typedef struct ScProgram { uint32_t id, vertexOffset, vertexLen, fragmentOffset, fragmentLen /* GLSL 450 in SC_TEXT, compiled at load */, attrFirst, attrCount, stride, bindingFirst, bindingCount, layout; } ScProgram;
typedef struct ScAttr { uint32_t location, format, offset; } ScAttr;
typedef struct ScBinding { uint32_t binding, type, count, stages; } ScBinding;
typedef struct ScSet { uint32_t id, program /* whose bindings */, writeFirst, writeCount; } ScSet;
typedef struct ScWrite { uint32_t binding, element, image, sampler, buffer, offset, range; } ScWrite;   /* image + sampler, or buffer + offset + range */
enum { SC_IN_MAIN = 1, SC_IN_SINGLE = 2, SC_IN_COLOUR = 4 };   /* the kinds of pass a pipeline is made for: the main scene pass, one-sample colour + depth, one-sample colour only */
enum { SC_PIPE_DEPTH_TEST = 1, SC_PIPE_DEPTH_WRITE = 2, SC_PIPE_DEPTH_BIAS = 4, SC_PIPE_BLEND = 8 };
typedef struct ScPipeline { uint32_t id, program, passes, topology, cull, frontFace, depthCompare, flags, colourMask, blendOp, blendOpAlpha, blendSrc, blendDst, blendSrcAlpha, blendDstAlpha, reserved; } ScPipeline;
typedef struct ScBuffer { uint32_t id, usage, size; } ScBuffer;   /* host visible, mapped; the core fills it (SC_OP_READY gives the address) */
enum { SC_TARGET_READ_DEPTH = 1 };
typedef struct ScTarget { uint32_t id, colour, depth /* 0 = none */, w, h, flags /* the depth is sampled after the pass */; } ScTarget;
typedef struct ScPass { uint32_t target, slot, rowFirst, rowCount; float clear[4], clearDepth; uint32_t reserved; } ScPass;   /* in order; viewport = the whole target */
enum { SC_ROW_DRAW = 0, SC_ROW_FULLSCREEN = 1,
       SC_ROW_VIEW = 4 /* the rows after it use pass slot `object`; state bit 0: they are drawn over everything before them (depth cleared); biasConstant: the blend constant alpha */ };
typedef struct ScRow {       /* one draw. fullscreen: three vertices, no buffers. */
  uint32_t kind, pipeline, set, drawSlot, vertexBuffer, indexBuffer, firstIndex, indexCount; int32_t vertexOffset;
  float biasConstant, biasSlope; uint32_t object, state, phase; double depthKey;   /* phase + depthKey: the list's sort position (as CR_GPU_SCENE_KEY) */
} ScRow;
enum { SC_ASK_IMAGE = 1 };
typedef struct ScQuestion { uint32_t kind, nameOffset, nameLen; } ScQuestion;   /* kind 1: does this image exist (any known extension)? The client answers one byte per row in SC_OP_WORLD */
typedef struct ScPatches { uint32_t count, offset[4]; float value[4]; } ScPatches;   /* CR_FRAME_VIEW's pass block patches */
typedef struct ScWorldIn { uint64_t answers; uint32_t answerCount; float anisotropy; uint32_t maxImages, maxSamplers, uniformAlign, depthSampled, passSlot, lightSlot, drawStride, drawCap, minimapSlot, lastPassSlot; } ScWorldIn;
typedef struct ScMap { uint32_t id, reserved; uint64_t address; } ScMap;
enum { SC_BUILT = 0, SC_ACTIVE = 1, SC_FAILED = 2, SC_NO_IMAGES = 3, SC_RETIRED = 4 };
typedef struct ScReadyIn { uint32_t group, status, mapCount, acceptCount; uint64_t maps /* ScMap rows of every mapped buffer */, accepted /* one byte per SC_IMAGE row: it exists */; } ScReadyIn;
typedef struct ScFrameIn { double view[16], proj[16], position[3], nearZ, farZ, fovY, time; uint64_t poses; uint32_t poseCount, planFlags, w, h; ScPatches patches; uint32_t reserved; } ScFrameIn;
typedef struct ScMinimapIn { double playerY, minY, time; uint64_t view /* QcMinimapOut */, poses; uint32_t poseCount; ScPatches patches; } ScMinimapIn;
typedef struct ScGroupIn { uint32_t group, w, h, reserved; } ScGroupIn;   /* w, h: the main view's size. SC_OP_STEP: a little of the group's remaining work; for group 0 only a fresh head (wanted / stale) for this size */
typedef struct ScDeriveIn { uint64_t pixels, usage /* int32[2], zero at the start of a build, one per worker */; uint32_t image, length; int32_t w, h; } ScDeriveIn;   /* RGBA8 in place; status 2 = no image */
/* ---- Objects (SC_OP_OBJECT, step 4): what the game shows besides the map. The client forwards what happened (a pickup exists, a weapon fired, where a player stands) and the core owns the models, materials,
   scene nodes, effects and draws. One input for every `what`; the fields each one reads are listed in qlrace2 render-core/NATIVE-CLIENT.md 12.9. The answer: one SC_OBJECT row, and when its revision is
   not the client's, group 3's tables. Image addresses are valid until the next SC_OP_OBJECT. Render thread, between frames. */
enum { SC_OBJ_PICKUP = 1, SC_OBJ_PICKUP_FILE = 2, SC_OBJ_MODEL = 3, SC_OBJ_BOARD = 4, SC_OBJ_PLATE = 5, SC_OBJ_BODY = 6, SC_OBJ_PEER_GUN = 7, SC_OBJ_ACCESSORY = 8, SC_OBJ_FLAG = 9, SC_OBJ_GUN = 10,
       SC_OBJ_GUN_FILE = 11, SC_OBJ_GUN_CUSTOM = 12, SC_OBJ_TRIGGERS = 13, SC_OBJ_SHOW_TRIGGERS = 14, SC_OBJ_PATH = 15, SC_OBJ_DRAW_PATH = 16, SC_OBJ_SPRAY = 17, SC_OBJ_UNSPRAY = 18, SC_OBJ_ICONS = 19,
       SC_OBJ_PLACE = 20, SC_OBJ_POSE = 21, SC_OBJ_SET_FLAG = 22, SC_OBJ_SHADOWS = 23, SC_OBJ_AVATARS = 24, SC_OBJ_GUN_PLACE = 25, SC_OBJ_GUN_LOOK = 26, SC_OBJ_GUN_GLOW = 27, SC_OBJ_ROTORS = 28,
       SC_OBJ_CLIPS = 29, SC_OBJ_MARK = 30, SC_OBJ_SPARKS = 31, SC_OBJ_BLAST = 32, SC_OBJ_PROJECTILE = 33, SC_OBJ_PROJECTILE_END = 34, SC_OBJ_CLEAR_OWN = 35, SC_OBJ_CLEAR_MARKS = 36, SC_OBJ_BEAM = 37,
       SC_OBJ_HOOK = 38, SC_OBJ_HOOK_END = 39, SC_OBJ_FX_UPDATE = 40, SC_OBJ_MARK_TIME = 41, SC_OBJ_WARM = 42, SC_OBJ_CHECK = 43,
       SC_OBJ_CHARACTER = 44 /* a player model: a0 / n0 the file (players/<id>.qchr of its pack), a1 / n1 its id (ASCII), a2 / n2 its skin as RGBA pixels, i0 / i1 the skin's width and height. From then on the core draws every
       player who chose it as that character: the host does nothing more */, SC_OBJ_COUNT = 45 };
// Behind SC_OBJ_COUNT, which stays what released clients were built with.
enum { SC_OBJ_GIVEN = 45 /* something the page gave the match (CR_PAGE_GIVE): i0 its type, a0 / n0 its files (ScFile rows), a1 / n1 its text, d0 to d7 its numbers, i1 how many; d8 to d10 the player's feet, d11 their view's
       yaw. Only the core knows what it is. The answer: result and flags; SC_OBJ_NEEDS_IMAGE: see there */ };
typedef struct ScFile { uint64_t data; uint32_t size; int32_t w, h /* an unpacked image: RGBA pixels, else 0 */, reserved; } ScFile;
typedef struct ScCharacterFile { int32_t rows[19], image, imageBytes; } ScCharacterFile;   /* the start of a player model file, what a host reads of it: where its skin is (PNG), to unpack it on a worker before SC_OBJ_CHARACTER */
typedef struct ScObjectIn { uint32_t what; int32_t handle, i[6]; double d[16]; uint64_t a[3]; uint32_t n[3], revision; } ScObjectIn;   /* a: addresses in this process, n: their element counts */
enum { SC_OBJ_NONE = -1 /* there is no such object (data: why, ASCII) */, SC_OBJ_NEEDS_FILE = -2 /* ask again with the file's bytes */,
       SC_OBJ_NEEDS_IMAGE = -3 /* SC_OBJ_GIVEN: value0 a file's row, value1 / value2 where in it an encoded image (PNG, JPEG) is and its bytes: unpack it on a worker, add it as the next file, ask again */ };
enum { SC_OBJ_FIRE_CLIP = 1 /* a view weapon with a "fire" clip */, SC_OBJ_HOLD = 2 /* SC_OBJ_GIVEN: value1 1: the view model of weapon value0 is the object `result` from now on; 0: its own again */ };
enum { SC_CLIPS_UPDATE = 0 /* every frame it is held: d0 seconds, i1 trigger held */, SC_CLIPS_RESTART = 1, SC_CLIPS_FIRED = 2, SC_CLIPS_EMPTIED = 3 /* the trigger pulled with no ammo */ };   /* SC_OBJ_CLIPS i0; the core plays and poses, another handle than the last starts from idle */
typedef struct ScObject { int32_t result /* a handle or a count */; uint32_t revision, flags, dataCount; uint64_t data; double value[6]; } ScObject;   /* data: SC_OBJ_CHECK: uint32 objects per `what` */
typedef struct ScPlace { int32_t handle, visible; double position[3], yaw, haloY; } ScPlace;   /* SC_OBJ_PLACE: one shown pickup */
typedef struct ScSpirv { uint32_t program, vertexWords, fragmentWords, reserved; uint64_t vertex, fragment; } ScSpirv;   /* the program's shaders compiled at core build time; a program without a row is compiled from its GLSL */
typedef struct ScRedo { uint32_t kind /* SC_IMAGE or SC_SET */, index; } ScRedo;

#ifdef __cplusplus
static_assert(sizeof(ScObjectIn) == 200 && sizeof(ScObject) == 72 && sizeof(ScPlace) == 48 && sizeof(ScFile) == 24 && sizeof(ScSpirv) == 32, "scene objects");
static_assert(sizeof(ScHead) == 32 && sizeof(ScImage) == 56 && sizeof(ScSampler) == 28 && sizeof(ScProgram) == 44 && sizeof(ScPipeline) == 64 && sizeof(ScTarget) == 24, "scene rows");
static_assert(sizeof(ScPass) == 40 && sizeof(ScRow) == 64 && sizeof(ScWorldIn) == 56 && sizeof(ScReadyIn) == 32 && sizeof(ScFrameIn) == 376 && sizeof(ScMinimapIn) == 80 && sizeof(ScDeriveIn) == 32, "scene inputs");
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* The client's supported (type, max version) list, sent once after load as a stream of CR_CAPABILITY records. The core emits only record types/versions listed here
   (anything newer needs crClientVersion() and an answer for this client). Returns the number of capabilities stored. */
uint32_t core_capabilities(const uint8_t* records, uint32_t len);
/* One frame's input events from the client as a record stream; unknown records are skipped. Writes this frame's output records to out (at most cap bytes, never a partial
   record) and returns the bytes written. */
uint32_t core_frame(const uint8_t* in_events, uint32_t in_len, uint8_t* out, uint32_t cap);
#ifdef __cplusplus
}
#endif

/* The one reader of a record stream (core, client and tests share it). Usage: CoreRecordReader r = {p, len, 0}; CoreRecord c; while (core_record_next(&r, &c)) { switch (c.type) ... } */
typedef struct CoreRecord { uint16_t type, version; uint32_t size; const uint8_t* payload; } CoreRecord;
typedef struct CoreRecordReader { const uint8_t* data; uint32_t len, pos; } CoreRecordReader;
/* Step 5: the HUD (render-core/text/core_hud.hpp, NATIVE-CLIENT.md 12.10). The client states facts; every rule (what is shown, where, in which order, what is clickable) is the core's. Strings are [length u32][UTF-8]. */
enum {
  CR_HUD_OP_RESET = 0,        /* a new match or view: elements, chat, Clippy, loading, layout and pointer state start over (the chat / console logs and the text field stay). Answered by CR_HUD_LIST with CR_HUD_A_READY */
  CR_HUD_OP_LAYOUT = 1,       /* {[value f64][name length u8][name]} to the end: the page's HUD settings by name (its "hud" object), all of them; a name the core does not know is ignored */
  CR_HUD_OP_ELEMENT = 2,      /* [element u32][kind u32][color u32][color2 u32][flags u32][aux u32][x f64][y f64][scale f64][num f64][d0 f64][d1 f64][d2 f64][until f64: clock of nowMs, 0 = until cleared][text string][links u32]{string} */
  CR_HUD_OP_CLEAR = 3,        /* [element u32: 0xFFFFFFFF = all] */
  CR_HUD_OP_CHAT = 4,         /* [text string]: the chat lines to show while the chat box is closed, oldest first, joined by newlines */
  CR_HUD_OP_CLIPPY = 5,       /* [since f64: when he appeared, clock of nowMs; < 0 = away][text string: empty keeps the last] */
  CR_HUD_OP_LOADING = 6,      /* [on u8][fraction f64: < 0 = no bar][text string] */
  CR_HUD_OP_LOG = 7,          /* [view u8: 0 chat, 1 console][op u8: 'c' clear, 'a' append, 'r' repeat, 'p' pop, 'g' collapse][rgba u32][flags u32][group u32][n u32][text string] */
  CR_HUD_OP_TAB = 8,          /* [text string]: the information board's JSON from the page; empty = forget it */
  CR_HUD_OP_TAB_CLOCK = 9,    /* [text string]: the board's clock, in the user's own time format */
  CR_HUD_OP_REPLAY_INFO = 10  /* [text string]: what the replay's control bar says about the run */
};
enum { CR_POINTER_DOWN = 0, CR_POINTER_MOVE = 1, CR_POINTER_UP = 2, CR_POINTER_WHEEL = 3, CR_POINTER_LEAVE = 4 /* the pointer left, or the view was hidden or lost the focus: a drag ends, nothing is hovered */ };
enum {
  CR_HUD_F_EMBEDDED = 1,      /* the page around the view owns the Tab board: it shows only while Tab is down */
  CR_HUD_F_TAB_DOWN = 2,
  CR_HUD_F_FOLLOW_POSE = 4,   /* followed > 0 and that player's pose is known */
  CR_HUD_F_SLICK = 8,         /* the surface under the viewed player is slick */
  CR_HUD_F_SHOW_FPS = 16,     /* the fps setting */
  CR_HUD_F_CGAZ = 32,         /* the strafe HUD setting */
  CR_HUD_F_CGAZ_FULL = 64,    /* its full style */
  CR_HUD_F_CHAT_HISTORY = 128,/* the chat text is the history view's (Tab held), not the fading feed */
  CR_HUD_F_MINIMAP = 256,     /* the minimap setting */
  CR_HUD_F_LOADING = 512,     /* no match yet: only the loading screen is wanted */
  CR_HUD_F_EDITOR = 1024,     /* the HUD editor's pass over hidden elements: the layout is drawn as it is, no view rule applies */
  CR_HUD_F_REPLAY = 2048      /* a replay (this core's qc_rp_apply wrote the numbers and the elements): laid out above the control bar, which is drawn below (viewHeight, replay*) */
};
typedef struct CrHudFacts {
  double nowMs;               /* a steady clock, ms */
  double yaw, pitch;          /* the view, radians */
  double fovY;                /* the camera's vertical field of view, degrees */
  double fovSetting;          /* the player's horizontal fov setting, degrees (the minimap's cone) */
  double conHeight, conOpacity, conScale;   /* console settings as the player set them */
  double cgazY;               /* the strafe HUD's place in QL's 480 lines, < 0 = the default */
  double playerX, playerZ;    /* the minimap's player */
  double speed;               /* horizontal speed for QL's speedometer styles, < 0 = the one in numbers */
  uint64_t numbers;           /* addresses in this process, 0 = none: TextHudFrame (sizes, fps and clock are not read), */
  uint64_t cgaz;              /* the core's strafe block (TextCgazState as qc_sim_cgaz writes it), */
  uint64_t minimapView;       /* QcMinimapOut, */
  uint64_t trail, ghost;      /* float x, z pairs */
  uint32_t width, height;     /* framebuffer pixels */
  float uiScale;              /* framebuffer pixels per layout pixel */
  uint32_t flags;             /* CR_HUD_F_* */
  int32_t followed;           /* -1 = playing, 0 = spectating nobody, > 0 = that player */
  int32_t weapon, selected, weaponState;   /* the weapon in hand, the wanted one, 0 ready / 1 firing / 2 dropping / 3 raising */
  uint32_t contents;          /* the eye point's contents bits */
  uint32_t keys;              /* the viewed player's key bits 0-5 */
  int32_t fps;                /* measured */
  uint32_t speedometer;       /* the setting: 0 off, 1-3 QL's, 4 Qrazy's */
  uint32_t minimapFlags, minimapBox, minimapTrailColor, minimapGhostColor;   /* the page's minimap options (TextMinimapState) */
  float minimapX, minimapY, minimapScale;
  uint32_t trailCount;        /* points in trail */
  uint32_t viewHeight;        /* CR_HUD_F_REPLAY: layout pixels above the control bar (qc_rp_strip) */
  uint32_t replayFlags;       /* TEXT_REPLAY_F_* (text_api.h) */
  double replayTime, replayDuration, replaySpeed;   /* seconds, seconds, the clock's factor */
} CrHudFacts;
enum {
  CR_HUD_A_READY = 1,         /* the answer to a reset */
  CR_HUD_A_OVER = 2,          /* the pointer is on something clickable: a press there is the HUD's, not the game's */
  CR_HUD_A_CARET = 4,         /* caret holds the text field's caret (for the input method's window) */
  CR_HUD_A_MINIMAP = 8        /* minimap holds the box to draw the minimap's world view in */
};
typedef struct CrHudAnswer {
  uint64_t list;              /* the finished draw list (hud_list.hpp), valid until the next CR_HUD_FRAME */
  uint32_t bytes;             /* 0 = nothing to draw */
  uint32_t flags;             /* CR_HUD_A_* */
  float minimap[4], caret[4]; /* framebuffer pixels: x, y, width, height */
  uint32_t minimapWanted;     /* for the next frame's facts: 1 = a minimap view, 2 = the trail too */
  uint32_t minimapFlags;      /* QcMinimapIn.flags for that view (QC_MINIMAP_ROTATE) */
} CrHudAnswer;

/* ---- Sounds (CR_SOUND_INPUT / CR_SOUND_LIST / CR_SOUND_PCM, step 6). The core decides every sound: which sample, how loud on which side, when it starts and stops. The client opens the samples the
   core names, mixes the voices the core starts and reports which of them are still there. Once per service pass: the pass's events, then CR_SOUND_OP_FRAME; the answer's rows are carried out in order.
   Rows are read in place, stepped by the answer's strides, valid until the next CR_SOUND_OP_OPEN / _FRAME. */
enum {
  CR_SOUND_OP_OPEN = 0,       /* [device rate u32]: a fresh mixer without voices. Forgets every asset and voice. Answered with CR_SOUND_A_READY and the samples to decode early */
  CR_SOUND_OP_FRAME = 1,      /* CrSoundFacts; the last record of the call. A shorter payload = zeros behind it. Answered by one CR_SOUND_LIST */
  CR_SOUND_OP_SET = 2,        /* [name length u8][name][value: UTF-8]: a value only the page knows, as the page gave it (true / false / number / text). Names the core does not know do nothing */
  CR_SOUND_OP_FACT = 3,       /* [kind i32][flags i32][emitter i32][group i32][gain f64][has position u8][position f64 x3][name: UTF-8]: something the page reports, unchecked (qrazy_core_api.h QC_SOUND_*) */
  CR_SOUND_OP_WATCHED = 4,    /* [received at f64: seconds][watched player number i32][the hub's sound message: JSON]: kept until its time comes */
  CR_SOUND_OP_WATCHED_DUE = 5,/* [the watched player's pose time f64][watched player number i32]: the messages due by then are heard now */
  CR_SOUND_OP_WATCHED_CLEAR = 6,
  CR_SOUND_OP_RENDER = 7,     /* [recipe u32][device rate u32][destination address u64][capacity u32: frames]: writes a generated sample, one channel of f32. Pure. Answered by CR_SOUND_PCM */
  CR_SOUND_OP_TEST = 8        /* [name: UTF-8]: plays one sample at the listener (a developer option) */
};
enum { CR_SOUND_F_BACKGROUND = 1 /* no window of the program has the focus */ };
typedef struct CrSoundFacts {
  double ear[3], yaw;         /* the listener: eye position, view yaw in radians (render axes) */
  uint64_t live;              /* address of liveCount u32: the voice ids the client still has (playing, silent, or waiting for their sample) */
  uint32_t liveCount;
  uint32_t flags;             /* CR_SOUND_F_* */
} CrSoundFacts;
enum { CR_SOUND_A_READY = 1 /* the answer to an open */, CR_SOUND_A_MORE = 2 /* send another CR_SOUND_OP_FRAME after carrying out this one */, CR_SOUND_A_LOST = 4 /* cues were dropped: the queue was full */ };
typedef struct CrSoundAnswer {
  uint64_t assets, commands;  /* addresses of CrSoundAsset and CrSoundCommand rows; assets first */
  uint32_t assetCount, commandCount, assetStride, commandStride;
  uint32_t flags;             /* CR_SOUND_A_* */
  float knee, range;          /* the limiter over the finished mix: up to knee unchanged, above it sign * (knee + range * tanh((|x| - knee) / range)) */
  uint32_t reserved;
} CrSoundAnswer;
enum { CR_SOUND_ASSET_EARLY = 1 /* decode it now, in the background, in the order of the rows */, CR_SOUND_ASSET_LATE = 2 /* its archive may still arrive: before looking, mount what has arrived; a miss is not final */ };
typedef struct CrSoundAsset {
  uint32_t id, flags;         /* never 0; CR_SOUND_ASSET_* */
  uint32_t recipe;            /* not 0: a generated sample (CR_SOUND_OP_RENDER), no text */
  uint32_t textLength;
  uint64_t text;              /* candidates, one per line, "<where> <path>": m = only the map's own archive, a = any mounted archive in mount order; '#' in a path = one or more digits, every match in mount
                                 order, and there the extensions of one name belong together. The first one that exists AND decodes is the sample; none = the sample is missing (its voices end) */
} CrSoundAsset;
enum { CR_SOUND_START = 1, CR_SOUND_STOP = 2, CR_SOUND_SET = 3 /* gains and the held flag */, CR_SOUND_SAMPLE = 4 /* the voice goes on with another sample at the same relative place */ };
enum { CR_SOUND_LOOP = 1, CR_SOUND_HELD = 2 /* silent, and it does not move on until a row without the flag */ };
typedef struct CrSoundCommand {
  uint32_t what, voice, asset, flags;
  float mono[2];              /* a one-channel sample s: left = s * mono[0], right = s * mono[1] */
  float stereo[4];            /* a two-channel sample l, r: left = l * [0] + r * [1], right = l * [2] + r * [3] */
  float phase;                /* START: the place to begin at, 0..1 of the length */
  float limit, fade;          /* START: a sample longer than limit seconds ends there, fading out over the last fade seconds; 0 = whole */
  float reserved;
} CrSoundCommand;

/* ---- The hub (CR_HUB_INPUT / CR_HUB_LIST, step 7). The core knows what the hub, the page's hub messages, votes, the followed player's lines, the leaderboard ghost and the finished runs mean. The client
   owns the socket: it reports what the socket did, hands over every received message as it is, carries the answer's rows out in order and asks for the next message to send while the socket has room.
   Addresses are in the same process. What a row points at is valid until the next op other than _NEXT and _TOOK; what the client hands over must stay until the call returns, a page message until
   the core did not answer CR_HUB_HELD for it. Texts are not terminated by a zero. Every op that takes a time takes seconds on one clock that never runs backwards. */
enum {
  CR_HUB_OP_PROBE = 0,        /* does this core run the hub? Changes nothing. Asked before each connection; CR_HUB_READY = every other op works */
  CR_HUB_OP_PAGE = 1,         /* data = a hub message of the page (or a CR_HUB_INBOX row, a = 1), JSON; the core may rewrite these bytes. CR_HUB_HELD: offer the same message again after _NEXT */
  CR_HUB_OP_PEEK = 2,         /* data = a page message behind the held one, unchanged. CR_HUB_SUPERSEDES: drop the held one and everything before this one */
  CR_HUB_OP_OPENED = 3,       /* the socket a CR_HUB_CONNECT row asked for is up */
  CR_HUB_OP_CLOSED = 4,       /* the socket is down, or never came up: a = the close code, b = 1 a clean close, data = the reason */
  CR_HUB_OP_FRAME = 5,        /* data = one received message, untouched, a = 1 binary, now = when it was received. CR_HUB_HELD: send what waits (_NEXT), then offer it once more */
  CR_HUB_OP_NEXT = 6,         /* the socket has room: now. Answered by at most one CR_HUB_SEND row; none = nothing to send. The same message comes again until _TOOK */
  CR_HUB_OP_TOOK = 7,         /* the socket took the message of the last _NEXT */
  CR_HUB_OP_MAP_LOADING = 8,  /* another map is being opened, or the match is over */
  CR_HUB_OP_MAP_READY = 9,    /* data = the name of the map that is open now */
  CR_HUB_OP_MATCH = 10,       /* a match begins on the open map: what was told about the previous one's speed boards is forgotten */
  CR_HUB_OP_MODE = 11,        /* a = physics (1 pql, 2 vql), b = CR_HUB_MODE_*, data = the profile id: the own mode, sent whenever it is set (repeats go no further) */
  CR_HUB_OP_VIEW = 12,        /* a = who is watched (-1 nobody, 0 free fly, else their number), b = 1 the player is paused, typing or in a menu, c = 1 nothing of the match is shown or heard; now */
  CR_HUB_OP_POSE = 13,        /* time = the moment on the clock of qc_split_begin, in ns: samples the own pose. result = qc_view_net_state's */
  CR_HUB_OP_EVENT = 14,       /* data = one QcEvent of the player's own simulation; now */
  CR_HUB_OP_SPEEDS = 15,      /* data = the frame's QcHudFrame */
  CR_HUB_OP_TAUNT = 16,       /* data = the character voice; now: the player's own taunt */
  CR_HUB_OP_LOADED = 17,      /* data = the map's name: loaded, without a page to say so */
  CR_HUB_OP_STANDALONE = 18,  /* a client without a page joins: data = "address\nname\ntoken" (no token = the line is missing) */
  CR_HUB_OP_CLOCK = 19,       /* data = a HUD message of the page, JSON; now = when it was received. a = 1: a message without the clock means there is none.
                                 Answered by a CR_HUB_CLOCK row when it says something about the followed run's clock */
  CR_HUB_OP_CLOCK_MS = 20,    /* result = the followed run's time at `now` in ms, -1 = none */
  CR_HUB_OP_CLOCK_CLEAR = 21,
  CR_HUB_OP_GHOST = 22,       /* data = the page's ghost message, JSON (none = no ghost). Answered by a CR_HUB_GHOST row */
  CR_HUB_OP_RUN = 23,         /* data = a QcViewRun not yet released: kept (copied) until the page has it */
  CR_HUB_OP_RUN_ACK = 24,     /* a = the serial the page acknowledged */
  CR_HUB_OP_RUN_EXPECT = 25,  /* a = the serial the page gave the recording it asked for */
  CR_HUB_OP_RUN_FAILED = 26,  /* a = that serial: there was nothing to record */
  CR_HUB_OP_RUN_DROP = 27,    /* no recording asked for so far will come */
  CR_HUB_OP_RUN_SEND = 28,    /* now: CR_HUB_SCRIPT rows of one run that is due. CR_HUB_MORE: ask again at once */
  CR_HUB_OP_HUD = 29,         /* data = the frame's QcHudFrame, extra = the map's name (extraSize), a = 1 its board speeds are not news: one CR_HUB_TEXT row with what changed, JSON; none = nothing did */
  CR_HUB_OP_HUD_RESET = 30    /* the next CR_HUB_OP_HUD tells everything */
};
enum { CR_HUB_MODE_STRAFE = 1, CR_HUB_MODE_HOOK = 2 };
typedef struct CrHubIn {       /* a shorter payload = zeros behind it, a longer one is cut (the struct only grows) */
  uint32_t op;
  int32_t a, b, c;
  double now;
  int64_t time;
  uint64_t data, extra;
  uint32_t size, extraSize;
} CrHubIn;
enum { CR_HUB_READY = 1 /* always set */, CR_HUB_HELD = 2, CR_HUB_SUPERSEDES = 4, CR_HUB_MORE = 8,
       CR_HUB_PUMP = 16 /* before the rows: send what waits now (_NEXT) */,
       CR_HUB_NEW_SESSION = 32 /* whatever was kept of the connection before (watched player, clocks, sounds) is over */,
       CR_HUB_NEW_MAP = 64 /* the watched player's sounds that still wait belong to a map that is over */ };
enum {                         /* CrHubRow.what */
  CR_HUB_CONNECT = 1,          /* open a socket to the address in data, if the client allows that address; report _OPENED or _CLOSED */
  CR_HUB_DISCONNECT = 2,       /* close the socket (not reported) */
  CR_HUB_SEND = 3,             /* data = a message, a = 1 binary, b = 1 may be dropped by CR_HUB_DROP until it starts to go out */
  CR_HUB_DROP = 4,             /* drop a message with b = 1 the socket has not started to send */
  CR_HUB_PAGE = 5,             /* an event for the page's socket object: name = its type, a = the page's socket number, data; b = 1: a close, code and clean are meant too */
  CR_HUB_INBOX = 6,            /* put data into the page's queue, behind what waits there; offer it with a = 1 */
  CR_HUB_WATCHED = 7,          /* data = the watched player's sounds, a = their number, value = when received: for the sound rules (CR_SOUND_OP_WATCHED) */
  CR_HUB_MOVERS = 8,           /* the watched player's movers: data = size f64 values for qc_view_movers (5 each), a = their number, value = when received */
  CR_HUB_ITEMS = 9,            /* the items the watched player took: data = size i32 for qc_view_items, a = their number */
  CR_HUB_CLOCK = 10,           /* data = CrHubClock */
  CR_HUB_GHOST = 11,           /* data = CrHubGhost */
  CR_HUB_SCRIPT = 12,          /* data = a script the client runs in the page */
  CR_HUB_TEXT = 13,
  CR_HUB_LOG = 14              /* a line for the client's log (never message contents) */
};
typedef struct CrHubRow {
  uint32_t what;
  int32_t a, b, code, clean;
  uint32_t size;               /* of data, in bytes unless the row says otherwise */
  uint64_t data, name;         /* name = a zero-terminated text or 0 */
  double value;
} CrHubRow;
typedef struct CrHubAnswer { uint64_t rows; uint32_t count, stride, flags; int32_t result; } CrHubAnswer;
typedef struct CrHubClock { double t, at; int32_t present, running, paused, reserved; } CrHubClock;   /* the followed run's time t, valid at `at`; present 0 = none */
typedef struct CrHubGhost {
  uint64_t rows, name, sub;    /* rows = count * 14 f64; name / sub: the plate's lines */
  double time;
  uint32_t count, nameSize, subSize, plateKey;
  int32_t on, show, path;      /* on 0 = no ghost; show, path: 0 / 1, -1 = the player's setting decides */
  int32_t reserved;
} CrHubGhost;

/* ---- The page's match messages (CR_PAGE_INPUT / CR_PAGE_PLAN, step 7): read and checked by the core. The client looks at the route, builds the command line from the rows, in order, out of its OWN options
   and its OWN store, and still applies its own limits to each. */
enum { CR_PAGE_UNKNOWN = 0 /* refused: error says why */, CR_PAGE_HUB = 1 /* for CR_HUB_OP_PAGE */, CR_PAGE_START = 2, CR_PAGE_STOP = 3, CR_PAGE_RESUME = 4, CR_PAGE_MENU = 5,
       CR_PAGE_MATCH = 6 /* for the running match, as it is */, CR_PAGE_MATCH_ALWAYS = 7 /* the same, also behind the menu */,
       CR_PAGE_OBJECT = 8 /* for the running match, also behind the menu: what the rows 8 to 11 name, nothing of the message itself. Only for a page whose client said objects: 1 in its "started" answer */ };
enum {                         /* CrPageRow.what */
  CR_PAGE_FLAG = 1,            /* option */
  CR_PAGE_VALUE = 2,           /* option + value; a = 1: quoted */
  CR_PAGE_ARCHIVE = 3,         /* option + the stored asset (kind, key), quoted. a = 1: the start is refused when it is not stored, else the row is skipped */
  CR_PAGE_FILE = 4,            /* option + "value=<the stored asset (kind, key)>", quoted; skipped when it is not stored */
  CR_PAGE_PACKS = 5,           /* option + every stored asset of this kind whose key, up to a '?', starts with key and ends with value; newest first; those already in the command are skipped */
  CR_PAGE_DATA = 6,            /* option + the client's own file for it, holding value */
  CR_PAGE_FORWARD = 7          /* not an option: the match gets key + the stored asset's path as JSON text + value instead of the message; the asset is (kind, name) */,
  CR_PAGE_GIVE = 8,            /* ask SC_OBJ_GIVEN once the files below are read: a = its type, name = its text, key = its numbers (f64 each, at most 8) */
  CR_PAGE_STORED = 9,          /* its next file: in the stored asset (kind, key) the archive's entry `value`, or with no value the asset itself */
  CR_PAGE_BYTES = 10,          /* its next file: value = its bytes as base64 text, inside the message itself (not zero-terminated) */
  CR_PAGE_MOUNT = 11           /* the stored archive (kind, key) joins the match's files, behind those it has */
};
typedef struct CrPageText { uint64_t data; uint32_t size, reserved; } CrPageText;   /* also zero-terminated */
typedef struct CrPageRow { uint32_t what; int32_t a; CrPageText name /* the option */, kind, key, value; } CrPageRow;
typedef struct CrPageAnswer {
  uint64_t rows; uint32_t count, stride;
  uint32_t route; int32_t start;                /* start 1 = the page asked for a start, also when it is refused */
  CrPageText code, error;                       /* why it is refused: a word for the page, a line for the log */
} CrPageAnswer;

/* Step 8: the keyboard and the text field (render-core/text/text_input.hpp, NATIVE-CLIENT.md 12.14). Raw facts only. `code` = the physical key as a DOM KeyboardEvent.code string; every time is ms on one clock. */
enum {
  CR_TEXT_OP_RESET = 0,       /* [now f64]: a match begins: no box, no keys; an open console and its line are kept for CR_TEXT_OP_RESTORE */
  CR_TEXT_OP_KEY = 1,         /* [down u8][repeat u8: the system's auto repeat][use u8: CR_TEXT_KEY_*][held u8: the modifiers really down now, 1 shift 2 ctrl 4 alt 8 meta, 255 = not known]
                                 [plain u32][shifted u32: the characters this key makes in the active layout without and with Shift, 0 = none]
                                 [repeat delay ms u32][repeat rate f32: per second, 0 = the system sends repeats itself][now f64][code string] */
  CR_TEXT_OP_TEXT = 2,        /* [when it arrived f64][text string]: what the system composed */
  CR_TEXT_OP_PREEDIT = 3,     /* [when f64][caret from, to, underline from, to: u32 bytes][text string]; empty = none */
  CR_TEXT_OP_OPEN = 4,        /* [mode u32: TF_CHAT ..][now f64][code string: the key that opens it, empty = the one just pressed] */
  CR_TEXT_OP_CLOSE = 5,       /* [reason u32][keep u8: 1 = remember an open console][now f64] */
  CR_TEXT_OP_RESTORE = 6,     /* [now f64]: the remembered console opens again (at most a minute later) */
  CR_TEXT_OP_PASTE = 7,       /* [text string] */
  CR_TEXT_OP_TICK = 8,        /* [now f64][dt ms f64]: once a frame while CrTextAnswer.state or CR_TEXT_A_WAITING says so */
  CR_TEXT_OP_KEYS_UP = 9      /* the keyboard was lost: nothing is held */
};
enum { CR_TEXT_KEY_ANY = 0 /* the field when it is open, else Tab and Esc */, CR_TEXT_KEY_FIELD = 1 /* captured for the field */, CR_TEXT_KEY_NOTE = 2 /* only remembered: it may open a box */ };
enum { CR_TEXT_A_READY = 1, CR_TEXT_A_CONSUMED = 2, CR_TEXT_A_TAB_DOWN = 4 /* the information board */, CR_TEXT_A_TAB_UP = 8, CR_TEXT_A_MENU = 16 /* Esc outside a box */, CR_TEXT_A_WAITING = 32 /* tick although no box is open */ };
typedef struct CrTextAnswer { uint32_t state /* TF_STATE_* */, flags /* CR_TEXT_A_* */; } CrTextAnswer;

static inline uint16_t core_rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t core_rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline int core_record_next(CoreRecordReader* r, CoreRecord* out) {
  if (!r->data || r->pos > r->len || r->len - r->pos < CORE_RECORD_HEADER) return 0;
  const uint8_t* h = r->data + r->pos;
  const uint32_t size = core_rd32(h + 4);
  if (size > r->len - r->pos - CORE_RECORD_HEADER) { r->pos = r->len; return 0; }   /* truncated: stop, never read past the end */
  out->type = core_rd16(h); out->version = core_rd16(h + 2); out->size = size; out->payload = h + CORE_RECORD_HEADER;
  r->pos += CORE_RECORD_HEADER + size;
  return 1;
}
/* Appends one record to buf (cap bytes, *pos advanced); returns 0 and writes nothing when it does not fit. */
static inline int core_record_put(uint8_t* buf, uint32_t cap, uint32_t* pos, uint16_t type, uint16_t version, const void* payload, uint32_t size) {
  if (*pos > cap || cap - *pos < CORE_RECORD_HEADER || size > cap - *pos - CORE_RECORD_HEADER) return 0;
  uint8_t* h = buf + *pos; const uint8_t* s = (const uint8_t*)payload;
  h[0] = (uint8_t)type; h[1] = (uint8_t)(type >> 8); h[2] = (uint8_t)version; h[3] = (uint8_t)(version >> 8);
  h[4] = (uint8_t)size; h[5] = (uint8_t)(size >> 8); h[6] = (uint8_t)(size >> 16); h[7] = (uint8_t)(size >> 24);
  for (uint32_t i = 0; i < size; i++) h[CORE_RECORD_HEADER + i] = s[i];
  *pos += CORE_RECORD_HEADER + size;
  return 1;
}

/* The one payload field reader/writer (core, client, tests). A read past the payload's end sets bad and returns 0; check bad once after reading a record. */
typedef struct CoreFields { const uint8_t* p; uint32_t size, pos; int bad; } CoreFields;
static inline const uint8_t* core_f_take(CoreFields* f, uint32_t n) { if (f->bad || n > f->size - f->pos) { f->bad = 1; return 0; } const uint8_t* q = f->p + f->pos; f->pos += n; return q; }
static inline uint8_t core_f8(CoreFields* f) { const uint8_t* q = core_f_take(f, 1); return q ? q[0] : 0; }
static inline uint16_t core_f16(CoreFields* f) { const uint8_t* q = core_f_take(f, 2); return q ? core_rd16(q) : 0; }
static inline uint32_t core_f32(CoreFields* f) { const uint8_t* q = core_f_take(f, 4); return q ? core_rd32(q) : 0; }
static inline float core_ffloat(CoreFields* f) { union { uint32_t u; float x; } v; v.u = core_f32(f); return v.x; }
typedef struct CoreWriter { uint8_t* p; uint32_t cap, pos; int bad; } CoreWriter;
static inline void core_w_bytes(CoreWriter* w, const void* s, uint32_t n) { if (w->bad || n > w->cap - w->pos) { w->bad = 1; return; } const uint8_t* b = (const uint8_t*)s; for (uint32_t i = 0; i < n; i++) w->p[w->pos + i] = b[i]; w->pos += n; }
static inline void core_w8(CoreWriter* w, uint8_t v) { core_w_bytes(w, &v, 1); }
static inline void core_w16(CoreWriter* w, uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; core_w_bytes(w, b, 2); }
static inline void core_w32(CoreWriter* w, uint32_t v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; core_w_bytes(w, b, 4); }
static inline void core_wfloat(CoreWriter* w, float x) { union { uint32_t u; float x; } v; v.x = x; core_w32(w, v.u); }
static inline double core_fdouble(CoreFields* f) { const uint8_t* q = core_f_take(f, 8); union { uint64_t u; double x; } v; v.u = 0; if (q) v.u = (uint64_t)core_rd32(q) | ((uint64_t)core_rd32(q + 4) << 32); return v.x; }
static inline void core_wdouble(CoreWriter* w, double x) { union { uint64_t u; double x; } v; v.x = x; core_w32(w, (uint32_t)v.u); core_w32(w, (uint32_t)(v.u >> 32)); }
#endif
