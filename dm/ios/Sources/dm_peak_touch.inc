// dm_peak_touch.inc - peak blasphemy phone controls (title
// 010040801A4C8000), layout after the first game's iPhone controls:
// floating left stick, right cluster sword/jump/heal, small top
// map/menu keys. Included by the classic-engine overlay inside
// DmGamepad's @implementation (scripts/build_tonton_ios.py).
// DM_PEAK_TOUCH=0 restores the stock pad exactly.
//
// Proven guest actions (profile route): stick/D-pad move, B jump,
// Y attack, X heal, Up interact, A menu confirm. Dash/block/prayer/
// special/map/inventory/weapon actions are NOT proven for this game,
// so the shoulder keys stay labelled L/R/ZL/ZR (plain pad buttons,
// presses logged) until device logs prove what each one does.
//
//   ATK=Y  JUMP=B  HEAL=X  USE=Up  OK=A  MENU=Plus  small: -, L, R,
//   ZL, ZR, small D-pad. Dynamic left stick centres where the finger
//   lands. No camera drag (2D game): unclaimed touches do nothing.
//   The stock diamond/shoulders are hidden.
enum { PK_C_BTN = 20, PK_C_DPAD, PK_C_STICK, PK_C_CAM };
enum { PK_ATK, PK_JUMP, PK_HEAL, PK_USE, PK_OK, PK_MENU, PK_MINUS,
       PK_L, PK_R, PK_ZL, PK_ZR, PK_N };
static const int pk_bit[PK_N] = { B_Y, B_B, B_X, B_UP, B_A, B_PLUS,
                                  B_MINUS, B_L, B_R, B_ZL, B_ZR };
static NSString *const pk_name[PK_N] = { @"ATK", @"JUMP", @"HEAL", @"USE",
    @"OK", @"MENU", @"-", @"L", @"R", @"ZL", @"ZR" };

// Input counters read by the [peak] log line in the renderer (weak extern
// there, so non-iOS builds without DmGamepad still link).
volatile uint64_t dm_peak_input_samples, dm_peak_input_presses, dm_peak_cam_drags;
__attribute__((weak)) extern void dm_peak_crumb(const char *, ...);

static CAShapeLayer *pk_key[PK_N], *pk_lab_bg;
static CATextLayer *pk_lab[PK_N];
static CAShapeLayer *pk_ring, *pk_knob, *pk_dpad[4];
static BOOL pk_layers_ready;
static CGPoint pk_stick_origin, pk_stick_now, pk_cam_last;
static BOOL pk_stick_active, pk_cam_active;
static double pk_cam_time;
static int32_t pk_cam_rx, pk_cam_ry;
static uint64_t pk_btn_bits, pk_dpad_bits;

- (BOOL)peakEnabled {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DM_PEAK_TOUCH");
        on = e ? atoi(e) != 0
               : strcasecmp(DM_GAME_ID, "010040801A4C8000") == 0;
        if (on) LOG("front end: peak blasphemy touch controls on "
                    "(ATK=Y JUMP=B HEAL=X USE=Up OK=A MENU=Plus; "
                    "L/R/ZL/ZR plain pad keys, actions unproven; "
                    "DM_PEAK_TOUCH=0 restores the stock pad)");
    }
    return on;
}
- (BOOL)pkLogOn {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_PEAK_LOG"); on = !(e && !strcmp(e, "0")); }
    return on;
}
- (CGFloat)pkSens {
    static CGFloat s = 0;
    if (!s) {
        const char *e = getenv("DM_PEAK_CAM_SENS");
        s = e && atof(e) > 0 ? (CGFloat)atof(e) : 1.35;
        if (s < 0.2) s = 0.2; if (s > 4) s = 4;
    }
    return s;
}
- (void)pkEnsureLayers {
    if (pk_layers_ready) return;
    pk_layers_ready = YES;
    pk_ring = shape(_controls); pk_ring.fillColor = k_ringFill.CGColor;
    pk_knob = shape(_controls);
    for (int i = 0; i < PK_N; i++) {
        pk_key[i] = shape(_controls);
        pk_lab[i] = label(pk_key[i], pk_name[i]);
    }
    for (int i = 0; i < 4; i++) pk_dpad[i] = shape(_controls);
}
// Geometry in points. u matches the stock pad's unit (430 pt tall = 1).
- (CGPoint)pkCenter:(int)i {
    CGRect s = self.corner; CGFloat u = self.u;
    CGFloat L = CGRectGetMinX(s), R = CGRectGetMaxX(s);
    CGFloat T = CGRectGetMinY(self.safe), B = CGRectGetMaxY(s);
    switch (i) {
        case PK_JUMP:  return CGPointMake(R - 78 * u, B - 66 * u);
        case PK_ATK:   return CGPointMake(R - 168 * u, B - 84 * u);
        case PK_HEAL:  return CGPointMake(R - 92 * u, B - 168 * u);
        case PK_USE:   return CGPointMake(R - 248 * u, B - 92 * u);
        case PK_OK:    return CGPointMake(R - 196 * u, B - 176 * u);
        case PK_ZR:    return CGPointMake(R - 52 * u, B - 252 * u);
        case PK_R:     return CGPointMake(R - 140 * u, B - 252 * u);
        case PK_ZL:    return CGPointMake(L + 64 * u, B - 238 * u);
        case PK_L:     return CGPointMake(L + 64 * u, B - 158 * u);
        case PK_MENU:  return CGPointMake(R - 54 * u, T + 40 * u);
        case PK_MINUS: return CGPointMake(R - 122 * u, T + 40 * u);
        default:       return CGPointMake(L + 54 * u, T + 40 * u);
    }
}
- (CGFloat)pkRadius:(int)i {
    CGFloat u = self.u;
    switch (i) {
        case PK_JUMP: return 40 * u;
        case PK_ATK: return 36 * u;
        case PK_HEAL: case PK_USE: case PK_OK: return 30 * u;
        case PK_MENU: return 25 * u;
        default: return 22 * u;   // minus / L / R / ZL / ZR
    }
}
- (CGPoint)pkDpadCenter {
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMinX(s) + 158 * u, CGRectGetMaxY(s) - 222 * u);
}
- (CGFloat)pkDpadR { return 36 * self.u; }
- (CGPoint)pkStickHome {
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMinX(s) + 96 * u, CGRectGetMaxY(s) - 78 * u);
}
- (CGFloat)pkStickR { return 54 * self.u; }
static CGPathRef pkCircle(CGPoint c, CGFloat r) {
    return CGPathCreateWithEllipseInRect(CGRectMake(c.x - r, c.y - r, 2 * r, 2 * r), NULL);
}
- (void)pkPlaceLabel:(CATextLayer *)t center:(CGPoint)c size:(CGFloat)fs {
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, fs, NULL);
    t.font = f; t.fontSize = fs;
    CGFloat h = CTFontGetAscent(f) + CTFontGetDescent(f) + CTFontGetLeading(f), w = fs * 4.2;
    t.frame = CGRectMake(c.x - w / 2, c.y - h / 2, w, h);
    CFRelease(f);
}
- (void)peakLayout {
    UIWindowScene *ws = self.window.windowScene;
    if (ws) atomic_store(&g_iface_orient, (int)ws.effectiveGeometry.interfaceOrientation);
    [self pkEnsureLayers];
    CGFloat u = self.u;
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    _controls.frame = self.layer.bounds;
    for (int i = 0; i < PK_N; i++) {
        CGPoint c = [self pkCenter:i]; CGFloat r = [self pkRadius:i];
        CGPathRef p = pkCircle(c, r);
        pk_key[i].path = p; pk_key[i].shadowPath = p; CGPathRelease(p);
        [self pkPlaceLabel:pk_lab[i] center:c size:(r > 28 * u ? 15 : 12) * u];
    }
    // Small D-pad: four arm wedges around its centre.
    CGPoint dc = [self pkDpadCenter]; CGFloat dr = [self pkDpadR];
    static const CGFloat dx_[4] = {0, 1, 0, -1}, dy_[4] = {-1, 0, 1, 0};
    for (int i = 0; i < 4; i++) {
        CGPoint c = CGPointMake(dc.x + dx_[i] * dr * 0.62, dc.y + dy_[i] * dr * 0.62);
        CGPathRef p = pkCircle(c, dr * 0.42);
        pk_dpad[i].path = p; pk_dpad[i].shadowPath = p; CGPathRelease(p);
    }
    CGPoint home = pk_stick_active ? pk_stick_origin : [self pkStickHome];
    CGPathRef rp = pkCircle(home, [self pkStickR]);
    pk_ring.path = rp; pk_ring.shadowPath = rp; CGPathRelease(rp);
    CGFloat k = 26 * u;
    pk_knob.bounds = CGRectMake(0, 0, 2 * k, 2 * k);
    CGPathRef kp = pkCircle(CGPointMake(k, k), k);
    pk_knob.path = kp; pk_knob.shadowPath = kp; CGPathRelease(kp);
    [CATransaction commit];
    [self peakRefresh];
}
- (void)peakRefresh {
    if (!pk_layers_ready) return;
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int i = 0; i < PK_N; i++) {
        BOOL on = (pk_btn_bits >> pk_bit[i]) & 1;
        pk_key[i].fillColor = (on ? k_on : k_idle).CGColor;
        pk_lab[i].foregroundColor = (on ? k_textOn : k_text).CGColor;
    }
    static const int db[4] = {B_UP, B_RIGHT, B_DOWN, B_LEFT};
    for (int i = 0; i < 4; i++) {
        BOOL on = (pk_dpad_bits >> db[i]) & 1;
        pk_dpad[i].fillColor = (on ? k_on : k_idle).CGColor;
    }
    CGPoint home = pk_stick_active ? pk_stick_origin : [self pkStickHome];
    CGPoint o = CGPointZero;
    if (pk_stick_active) {
        o = CGPointMake(pk_stick_now.x - home.x, pk_stick_now.y - home.y);
        CGFloat d = hypot(o.x, o.y), R = [self pkStickR];
        if (d > R) { o.x *= R / d; o.y *= R / d; }
    }
    pk_knob.position = CGPointMake(home.x + o.x, home.y + o.y);
    pk_knob.fillColor = (pk_stick_active ? k_on : k_idle).CGColor;
    pk_ring.hidden = pk_knob.hidden = NO;
    [CATransaction commit];
}
- (void)peakApplyLayout {
    [self pkEnsureLayers];
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int b = 0; b < B_N; b++) _key[b].hidden = YES;
    _ring.hidden = _knob.hidden = _swap.hidden = YES;
    _run.hidden = _aim.hidden = _throw.hidden = YES;
    _gas.hidden = _brake.hidden = YES;
    for (int i = 0; i < PK_N; i++) pk_key[i].hidden = NO;
    for (int i = 0; i < 4; i++) pk_dpad[i].hidden = NO;
    [CATransaction commit];
    [self setNeedsLayout];
}
- (int)pkButtonAt:(CGPoint)p {
    int best = -1; CGFloat bd = 1e9;
    for (int i = 0; i < PK_N; i++) {
        CGFloat d = dist(p, [self pkCenter:i]) / ([self pkRadius:i] * 1.3);
        if (d <= 1 && d < bd) { bd = d; best = i; }
    }
    return best;
}
- (uint64_t)pkDpadAt:(CGPoint)p {
    CGPoint c = [self pkDpadCenter];
    CGFloat dx = p.x - c.x, dy = p.y - c.y;
    if (hypot(dx, dy) < [self pkDpadR] * 0.25) return 0;
    double a = atan2(-dy, dx) * 180 / M_PI; uint64_t m = 0;
    if (a > -67.5 && a < 67.5) m |= 1ull << B_RIGHT;
    if (a > 22.5 && a < 157.5) m |= 1ull << B_UP;
    if (a > 112.5 || a < -112.5) m |= 1ull << B_LEFT;
    if (a < -22.5 && a > -157.5) m |= 1ull << B_DOWN;
    return m;
}
- (void)pkInputLog:(const char *)what {
    if (![self pkLogOn]) return;
    static int n;
    if (n++ < 300) LOG("[peak-input] %s btn=%#llx dpad=%#llx stick=%d cam=%d",
        what, (unsigned long long)pk_btn_bits, (unsigned long long)pk_dpad_bits,
        pk_stick_active, pk_cam_active);
}
- (void)pkRecompute {
    uint64_t btn = 0, dpad = 0;
    for (UITouch *t in _owner) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == PK_C_BTN) btn |= 1ull << (v >> 8);
        else if (c == PK_C_DPAD) dpad |= [self pkDpadAt:[t locationInView:self]];
    }
    uint64_t pressed = btn & ~pk_btn_bits;
    if (pressed) {
        dm_peak_input_presses += __builtin_popcountll(pressed);
        for (int i = 0; i < PK_N; i++)
            if (pressed & (1ull << pk_bit[i])) {
                char buf[64]; snprintf(buf, sizeof buf, "press %s", pk_name[i].UTF8String);
                pk_btn_bits = btn; [self pkInputLog:buf];
                if (&dm_peak_crumb) dm_peak_crumb("input %s", buf);
            }
    }
    pk_btn_bits = btn; pk_dpad_bits = dpad;
    int32_t lx = 0, ly = 0;
    if (pk_stick_active) {
        CGFloat dx = pk_stick_now.x - pk_stick_origin.x;
        CGFloat dy = pk_stick_now.y - pk_stick_origin.y;
        CGFloat R = [self pkStickR], d = hypot(dx, dy), dz = R * 0.12;
        if (d > dz) {
            CGFloat m = fmin((d - dz) / (R - dz), 1) / d;
            lx = (int32_t)lrint(dx * m * 32767);
            ly = (int32_t)lrint(-dy * m * 32767);
        }
    }
    dm_peak_input_samples++;
    pthread_mutex_lock(&g_mu);
    g_touch_face = btn & 0xf; g_touch_btn = dpad | (btn & ~0xfull);
    g_touch_lx = lx; g_touch_ly = ly;
    g_touch_rx = 0;
    g_touch_ry = 0;
    pthread_mutex_unlock(&g_mu);
    publish();
    [self peakRefresh];
}
- (void)peakTick {   // camera velocity decay: finger stopped = stick centred, camera stays
    if (![self peakEnabled] || !pk_cam_active) return;
    if (CACurrentMediaTime() - pk_cam_time > 0.07 && (pk_cam_rx || pk_cam_ry)) {
        pk_cam_rx = pk_cam_ry = 0;
        [self pkRecompute];
    }
}
- (void)peakResetState {
    pk_stick_active = pk_cam_active = NO;
    pk_cam_rx = pk_cam_ry = 0;
    pk_btn_bits = pk_dpad_bits = 0;
}
- (void)peakTouchesBegan:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        if (t.type == UITouchTypeIndirectPointer) continue;
        CGPoint p = [t locationInView:self];
        int hit = [self pkButtonAt:p];
        if (hit >= 0) {
            [_owner setObject:@(PK_C_BTN | (uint64_t)pk_bit[hit] << 8) forKey:t];
            continue;
        }
        if (dist(p, [self pkDpadCenter]) <= [self pkDpadR] * 1.3) {
            [_owner setObject:@(PK_C_DPAD) forKey:t];
            continue;
        }
        CGRect b = self.bounds;
        if (!pk_stick_active && p.x < b.size.width * 0.42 && p.y > b.size.height * 0.42) {
            [_owner setObject:@(PK_C_STICK) forKey:t];
            pk_stick_active = YES;
            pk_stick_origin = pk_stick_now = p;
            [self peakLayout];
            [self pkInputLog:"stick begin"];
            continue;
        }
        // anywhere unclaimed: nothing (2D game, no camera drag)
    }
    [self pkRecompute];
}
- (void)peakTouchesMoved:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff); CGPoint p = [t locationInView:self];
        if (c == PK_C_STICK) pk_stick_now = p;

    }
    [self pkRecompute];
}
- (void)peakEndTouches:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == PK_C_STICK) { pk_stick_active = NO; [self pkInputLog:"stick end"]; }

        [_owner removeObjectForKey:t]; [_faceOf removeObjectForKey:t];
    }
    [self pkRecompute];
    [self peakLayout];
}
