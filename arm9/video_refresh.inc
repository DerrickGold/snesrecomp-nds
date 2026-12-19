// Shared with the host refresh checks. The platform supplies OAM and the VBlank primitives.
static bool s_3d_swap_queued;    // a 3D buffer swap waits for the next published frame
static uint32_t s_3d_swap_mode;  // its glFlush argument
#if SNESDS_3D_REFRESH
static bool s_3d_scene;          // the prepared frame comes with a new scene
static int32_t s_glide_part = -1;  // no interpolation requested for the next scanout

void SnesDs_VideoHwSet3dRefresh(void (*hook)(bool scene))
{
    const int irq = enterCriticalSection();
    if (hook != s_3d_refresh) {
        s_3d_scene = false;
        s_glide_part = -1;
        s_3d_refresh = hook;
    }
    leaveCriticalSection(irq);
}

void SnesDs_VideoHwGlide(int part)
{
    s_glide_part = part < 0 ? 0 : part > kGlideWhole ? kGlideWhole : part;
}
#endif

void SnesDs_VideoHwQueue3dSwap(uint32_t flush_mode)
{
    s_3d_swap_mode = flush_mode;
    s_3d_swap_queued = true;
}

void SnesDs_VideoHwIssue3dSwap(void)
{
    if (!s_3d_swap_queued) return;
    s_3d_swap_queued = false;
#if SNESDS_3D_REFRESH
    if (s_3d_refresh) {
        s_3d_scene = true;  // the hook draws and swaps
        return;
    }
#endif
    glFlush(s_3d_swap_mode);
}

#if SNESDS_3D_REFRESH
static GlideBackground s_glide_bg;
static GlideObj s_glide_obj;

// The 3D picture that appeared with this VBlank was drawn during the last one.
// Show the tilted background and the moving sprites as they were then, take up
// what this VBlank published, and let the game draw the next picture.
static void Move3dLayers(const LineTables *t, bool published, bool scene, int32_t part)
{
    if (!t->use_tilt) {
        s_glide_bg.on = false;
    } else {
        if (s_glide_bg.on) GlideShow(&s_glide_bg, part);
        if (published)
            GlideArrive(&s_glide_bg, (GlidePlace){t->tilt_lines.origin, t->tilt.columns.origin, t->tilt_lines.step,
                                                  t->tilt.columns.step}, scene);
        if (s_glide_bg.on)
            WriteTilt(s_glide_bg.shown.x & (kGlideWrap - 1), s_glide_bg.shown.y & (kGlideWrap - 1),
                      s_glide_bg.shown.shear, s_glide_bg.shown.slope);
    }
    GlideObjShow(&s_glide_obj, part);
    uint32_t staged = s_glide_obj.count;
    for (unsigned i = 0; i < 8; ++i) staged |= s_oam_changed[i];
    if (published && (staged || !s_glide_obj.on)) {
        GlideObjRestore(&s_glide_obj, OAM, s_oam_stage);
        GlideObjArrive(&s_glide_obj, s_oam_stage, scene);
    }
    for (unsigned k = 0; k < s_glide_obj.count; ++k) {
        const GlideSprite *o = &s_glide_obj.sprite[k];
        OAM[o->index * 4] = o->attr0 | (o->shown[1] & 0xff);
        OAM[o->index * 4 + 1] = o->attr1 | (o->shown[0] & 0x1ff);
    }
}

static void Refresh3d(bool published)
{
    const bool scene = published && s_3d_scene;
    if (scene) s_3d_scene = false;
    const LineTables *t = s_front;
    const bool active = s_3d_refresh && t && t->use_game3d;
    if (active && s_glide_part >= 0) {
        Move3dLayers(t, published, scene, s_glide_part);
    } else {
        // OAM updates are sparse. A previously moved sprite may have no new
        // write this frame. Never read the stage buffer until it is published.
        GlideObjRestore(&s_glide_obj, OAM, published ? s_oam_stage : NULL);
        s_glide_obj.count = 0;
        s_glide_obj.on = s_glide_bg.on = false;
    }
    // A hook can leave the layer blank, or finish a move and stop drawing.
    s_glide_part = -1;
    if (s_3d_refresh) s_3d_refresh(scene);
}
#endif
