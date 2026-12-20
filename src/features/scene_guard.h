/* Draw-time safety net for the internal resolution.

   Normally hookedViewport/hookedScissors enlarge the game's 896x512 scene viewport and its
   scissor rectangles as the game sets them. On some systems (seen on native Windows D3D11)
   the scene buffer is enlarged but the matching viewport never arrives through the hook, so
   the scene is drawn at its original size into the corner of the big buffer and shows up as
   a small picture in the top-left of the screen.

   Before every draw into the enlarged scene buffer, this checks the viewport actually bound.
   If it is still in the game's original 1024x512 coordinates, it (and an active scissor
   rectangle) is scaled to the enlarged buffer. Draws that already have the enlarged viewport
   are left alone, so systems where the normal path works behave exactly as before. */

static volatile LONG sceneGuardFixes;

/* TRUE if the first bound render target is the enlarged gameplay colour buffer. */
static BOOL sceneTargetBound(ID3D11DeviceContext *c) {
    ID3D11RenderTargetView *rt = NULL;
    ID3D11DeviceContext_OMGetRenderTargets(c, 1, &rt, NULL);
    if (!rt)
        return FALSE;
    ID3D11Resource *r = NULL;
    ID3D11RenderTargetView_GetResource(rt, &r);
    ID3D11RenderTargetView_Release(rt);
    if (!r)
        return FALSE;
    ID3D11Texture2D *t = NULL;
    ID3D11Resource_QueryInterface(r, &texture2DIID, (void **)&t);
    ID3D11Resource_Release(r);
    if (!t)
        return FALSE;
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(t, &d);
    ID3D11Texture2D_Release(t);
    return d.Width == render.width && d.Height == render.height && d.Format == 28 && d.BindFlags == 0x28;
}

static BOOL fitsOriginalBuffer(const D3D11_VIEWPORT *v) {
    return v->TopLeftX >= 0 && v->TopLeftY >= 0 && v->Width > 0 && v->Height > 0 &&
           v->TopLeftX + v->Width <= 1024.0f && v->TopLeftY + v->Height <= 512.0f;
}

static void sceneGuard(ID3D11DeviceContext *c) {
    /* Only for real upscaling; below 1024 wide, original and scaled coordinates can overlap. */
    if (!customResolution || render.width <= 1024 ||
        ID3D11DeviceContext_GetType(c) != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11DeviceContext_RSGetViewports(c, &n, vp);
    if (!n || n > D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
        return;
    for (UINT i = 0; i < n; i++)
        if (!fitsOriginalBuffer(&vp[i]))
            return; /* already enlarged (normal path), or not a scene viewport */
    if (!sceneTargetBound(c))
        return;

    static BOOL reported;
    if (!reported) {
        reported = TRUE;
        logline(FALSE,
                "SCENE draw-time fix engaged: scene buffer bound with original-size viewport "
                "xy=%.3f,%.3f size=%.3fx%.3f count=%u; viewport hook calls=%ld scaled=%ld",
                vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height, n, viewportHookCalls,
                viewportHookScaled);
    }
    const float sx = render.width / 1024.0f, sy = render.height / 512.0f;
    for (UINT i = 0; i < n; i++) {
        vp[i].TopLeftX *= sx;
        vp[i].TopLeftY *= sy;
        vp[i].Width *= sx;
        vp[i].Height *= sy;
    }
    /* The game's own 896x512 viewport becomes exactly render.viewport x render.height,
       which is what aspect correction and FXAA look for. */
    if (n == 1 && vp[0].TopLeftX == 0 && vp[0].TopLeftY == 0 && vp[0].Height == (float)render.height &&
        vp[0].Width > render.viewport - 0.5f && vp[0].Width < render.viewport + 0.5f)
        vp[0].Width = render.viewport;
    ((VpFn)original(c, SLOT_CTX_SET_VIEWPORTS))(c, n, vp);
    InterlockedIncrement(&sceneGuardFixes);

    /* Scale active scissor rectangles that are still in original coordinates. */
    ID3D11RasterizerState *rs = NULL;
    ID3D11DeviceContext_RSGetState(c, &rs);
    BOOL scissor = FALSE;
    if (rs) {
        D3D11_RASTERIZER_DESC rd;
        ID3D11RasterizerState_GetDesc(rs, &rd);
        scissor = rd.ScissorEnable;
        ID3D11RasterizerState_Release(rs);
    }
    if (!scissor)
        return;
    D3D11_RECT sr[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT ns = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11DeviceContext_RSGetScissorRects(c, &ns, sr);
    if (!ns || ns > D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
        return;
    for (UINT i = 0; i < ns; i++)
        if (sr[i].left < 0 || sr[i].top < 0 || sr[i].right > 1024 || sr[i].bottom > 512)
            return;
    for (UINT i = 0; i < ns; i++) {
        sr[i].left = umi_floor_edge(sr[i].left, render.width, 1024);
        sr[i].top = umi_floor_edge(sr[i].top, render.height, 512);
        sr[i].right = umi_ceil_edge(sr[i].right, render.width, 1024);
        sr[i].bottom = umi_ceil_edge(sr[i].bottom, render.height, 512);
    }
    ((ScissorFn)original(c, SLOT_CTX_SET_SCISSORS))(c, ns, sr);
}
