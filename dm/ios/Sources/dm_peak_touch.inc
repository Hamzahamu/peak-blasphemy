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
enum { PK_C_BTN = 20, PK_C_DPAD, PK_C_STICK, PK_C_CAM, PK_C_EDIT, PK_C_SLIDER, PK_C_LIGHT };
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
static CAShapeLayer *pk_icon[PK_N];
static CALayer *pk_img[PK_N], *pk_stick_base_img, *pk_stick_knob_img;
static NSString *const pk_img_name[PK_N] = { @"attack", @"jump", @"flask", @"interact",
    @"inventory", nil, @"map", @"prayer", @"range", @"parry", @"dash" };
static CATextLayer *pk_lab[PK_N];
// Tiny pad badge (Hamza order, style from his screenshot): small white
// pill at the top-right corner of each literal icon, black bold text
// naming the actual pad control it sends. Follows drag/resize/light.
static CAShapeLayer *pk_badge_bg[PK_N], *pk_stick_badge_bg;
static CATextLayer *pk_badge[PK_N], *pk_stick_badge;
static NSString *const pk_badge_text[PK_N] = { @"Y", @"B", @"X", @"↑",
    @"A", @"+", @"−", @"L", @"R", @"ZL", @"ZR" };
static CAShapeLayer *pk_ring, *pk_knob, *pk_dpad[4], *pk_dpad_icon[4];
static BOOL pk_layers_ready;
static CGPoint pk_stick_origin, pk_stick_now, pk_cam_last;
static BOOL pk_stick_active, pk_cam_active;
static double pk_cam_time;
static int32_t pk_cam_rx, pk_cam_ry;
static uint64_t pk_btn_bits, pk_dpad_bits;
// Configurable touch (NX2Apple-style editor, Hamza order): offsets in u
// units from the default centres + one size scale, saved per game in
// Documents/peak_touch_layout.txt, restored on launch. Zero offsets and
// scale 1 are exactly the default layout above.
static CGFloat pk_off[PK_N][2], pk_dpad_off[2], pk_stick_off[2];
static CGFloat pk_scale = 1;
// Editor v2: per-control size multipliers (1 = exact default) + button
// light/opacity (1 = exact default look). pk_sel: -1 = ALL (global
// slider), 0..PK_N-1 button, PK_N dpad, PK_N+1 stick.
static CGFloat pk_btn_scale[PK_N], pk_dpad_scale = 1, pk_stick_scale = 1;
static CGFloat pk_opacity = 1;
static int pk_sel = -1;
static BOOL pk_layout_loaded, pk_editing;
static CAShapeLayer *pk_panel, *pk_slider_track, *pk_slider_knob;
static CAShapeLayer *pk_light_track, *pk_light_knob, *pk_all_bg;
static CATextLayer *pk_panel_lab, *pk_done_lab, *pk_reset_lab, *pk_all_lab;
static CAShapeLayer *pk_done_bg, *pk_reset_bg;
static int pk_menu_gen;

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
        pk_icon[i] = shape(_controls);
        pk_icon[i].fillColor = NULL;
        pk_icon[i].lineCap = kCALineCapRound; pk_icon[i].lineJoin = kCALineJoinRound;
        pk_lab[i] = label(pk_key[i], pk_name[i]);
        if (i != PK_MENU) pk_lab[i].hidden = YES;  // B1 icons, no names
    }
    for (int i = 0; i < 4; i++) { pk_dpad[i] = shape(_controls); pk_dpad_icon[i] = shape(_controls); }
    // Literal B1 touch sprites, private inputs only (dm/touch-icons/ in
    // the app bundle, never in this public repo). No drawn substitute:
    // a missing file leaves the ring only and logs once.
    NSString *iconDir = [[NSBundle mainBundle].resourcePath
        stringByAppendingPathComponent:@"dm/touch-icons"];
    for (int i = 0; i < PK_N; i++) {
        pk_img[i] = [CALayer layer];
        pk_img[i].contentsGravity = kCAGravityResizeAspect;
        if (pk_img_name[i]) {
            NSString *f = [iconDir stringByAppendingPathComponent:
                [pk_img_name[i] stringByAppendingString:@".png"]];
            UIImage *im = [UIImage imageWithContentsOfFile:f];
            if (im) pk_img[i].contents = (id)im.CGImage;
            else LOG("[peak-touch] b1-literal icon missing %s", f.UTF8String);
        }
        [_controls addSublayer:pk_img[i]];
    }
    pk_stick_base_img = [CALayer layer]; pk_stick_knob_img = [CALayer layer];
    for (int k = 0; k < 2; k++) {
        CALayer *l = k ? pk_stick_knob_img : pk_stick_base_img;
        l.contentsGravity = kCAGravityResizeAspect;
        NSString *f = [iconDir stringByAppendingPathComponent:
            k ? @"stick_knob.png" : @"stick_base.png"];
        UIImage *im = [UIImage imageWithContentsOfFile:f];
        if (im) l.contents = (id)im.CGImage;
        else LOG("[peak-touch] b1-literal icon missing %s", f.UTF8String);
        [_controls addSublayer:l];
    }
    LOG("[peak-touch] b1-literal icons loaded from private bundle");
    for (int i = 0; i < PK_N; i++) {
        pk_badge_bg[i] = shape(_controls);
        pk_badge_bg[i].fillColor = [UIColor colorWithWhite:1 alpha:0.96].CGColor;
        pk_badge_bg[i].strokeColor = NULL; pk_badge_bg[i].shadowOpacity = 0;
        pk_badge[i] = label(_controls, pk_badge_text[i]);
        pk_badge[i].foregroundColor = [UIColor blackColor].CGColor;
    }
    pk_stick_badge_bg = shape(_controls);
    pk_stick_badge_bg.fillColor = [UIColor colorWithWhite:1 alpha:0.96].CGColor;
    pk_stick_badge_bg.strokeColor = NULL; pk_stick_badge_bg.shadowOpacity = 0;
    pk_stick_badge = label(_controls, @"L");
    pk_stick_badge.foregroundColor = [UIColor blackColor].CGColor;
    LOG("[peak-touch] peak-pad-badge white pill top-right Y/B/X/up/A/plus/minus/L/R/ZL/ZR stick-L");
    pk_panel = shape(_controls); pk_done_bg = shape(_controls); pk_reset_bg = shape(_controls);
    pk_slider_track = shape(_controls); pk_slider_knob = shape(_controls);
    pk_light_track = shape(_controls); pk_light_knob = shape(_controls);
    pk_all_bg = shape(_controls);
    for (int i = 0; i < PK_N; i++) if (!pk_btn_scale[i]) pk_btn_scale[i] = 1;
    pk_panel_lab = label(pk_panel, @"EDIT CONTROLS");
    pk_done_lab = label(pk_done_bg, @"DONE");
    pk_reset_lab = label(pk_reset_bg, @"RESET");
    pk_all_lab = label(pk_all_bg, @"ALL");
    pk_panel.hidden = pk_done_bg.hidden = pk_reset_bg.hidden = pk_all_bg.hidden = YES;
    pk_slider_track.hidden = pk_slider_knob.hidden = YES;
    pk_light_track.hidden = pk_light_knob.hidden = YES;
}
- (NSString *)pkLayoutPath {
    NSString *doc = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    return [doc stringByAppendingPathComponent:@"peak_touch_layout.txt"];
}
- (void)pkLoadLayout {
    if (pk_layout_loaded) return;
    pk_layout_loaded = YES;
    NSString *body = [NSString stringWithContentsOfFile:[self pkLayoutPath] encoding:NSUTF8StringEncoding error:nil];
    if (!body) { LOG("[peak-touch] layout default (no peak_touch_layout.txt)"); return; }
    for (NSString *line in [body componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *f = [line componentsSeparatedByString:@" "];
        if (f.count == 2 && [f[0] isEqualToString:@"scale"])
            pk_scale = fmin(1.5, fmax(0.7, f[1].doubleValue));
        else if (f.count == 2 && [f[0] isEqualToString:@"opacity"])
            pk_opacity = fmin(1, fmax(0.15, f[1].doubleValue));
        else if (f.count == 3 && [f[0] isEqualToString:@"size"]) {
            CGFloat v = fmin(1.8, fmax(0.5, f[2].doubleValue));
            if ([f[1] isEqualToString:@"dpad"]) pk_dpad_scale = v;
            else if ([f[1] isEqualToString:@"stick"]) pk_stick_scale = v;
            else for (int i = 0; i < PK_N; i++)
                if ([f[1] isEqualToString:pk_name[i]]) pk_btn_scale[i] = v;
        }
        else if (f.count == 3) {
            CGFloat dx = fmin(320, fmax(-320, f[1].doubleValue));
            CGFloat dy = fmin(320, fmax(-320, f[2].doubleValue));
            if ([f[0] isEqualToString:@"dpad"]) { pk_dpad_off[0] = dx; pk_dpad_off[1] = dy; }
            else if ([f[0] isEqualToString:@"stick"]) { pk_stick_off[0] = dx; pk_stick_off[1] = dy; }
            else for (int i = 0; i < PK_N; i++)
                if ([f[0] isEqualToString:pk_name[i]]) { pk_off[i][0] = dx; pk_off[i][1] = dy; }
        }
    }
    LOG("[peak-touch] layout loaded scale=%.2f opacity=%.2f peak-touch-edit peak-touch-v2 b1-literal", pk_scale, pk_opacity);
}
- (void)pkSaveLayout {
    NSMutableString *b = [NSMutableString stringWithFormat:
        @"peak-touch-layout v2\nscale %.3f\nopacity %.3f\n", pk_scale, pk_opacity];
    for (int i = 0; i < PK_N; i++) {
        [b appendFormat:@"%@ %.1f %.1f\n", pk_name[i], pk_off[i][0], pk_off[i][1]];
        [b appendFormat:@"size %@ %.3f\n", pk_name[i], pk_btn_scale[i] ? pk_btn_scale[i] : 1];
    }
    [b appendFormat:@"dpad %.1f %.1f\nstick %.1f %.1f\nsize dpad %.3f\nsize stick %.3f\n",
        pk_dpad_off[0], pk_dpad_off[1], pk_stick_off[0], pk_stick_off[1],
        pk_dpad_scale, pk_stick_scale];
    BOOL ok = [b writeToFile:[self pkLayoutPath] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    LOG("[peak-touch] layout saved ok=%d scale=%.2f opacity=%.2f peak-touch-v2", ok, pk_scale, pk_opacity);
}
- (CGPoint)pkClamp:(CGPoint)c radius:(CGFloat)r {
    CGRect b = self.bounds;
    c.x = fmin(fmax(c.x, r), fmax(r, b.size.width - r));
    c.y = fmin(fmax(c.y, r), fmax(r, b.size.height - r));
    return c;
}
// Geometry in points. u matches the stock pad's unit (430 pt tall = 1).
- (CGPoint)pkDefaultCenter:(int)i {
    // Literal B1 geometry extracted from its Unity bundle (level1
    // RectTransforms, 1920x1080 canvas, anchor right/middle):
    // Attack(-339,-65,171) Jump(-432,-306,221) Flask(-116,232,109)
    // Interact(-582,34,141) Prayer(-288,185,123) Parry(-104,64,123)
    // Range(-101,-180,171) Dash(-153,-414,171); Map/Inventory docked
    // top centre+400/-70 size30, Inventory +60. Centres below are
    // those exact values as fractions. MENU has no B1 equivalent:
    // tiny top-right. Pad actions L/R/ZL/ZR/- still unproven.
    CGRect s = self.corner;
    CGFloat W = s.size.width, H = s.size.height;
    CGFloat L = CGRectGetMinX(s), T = CGRectGetMinY(s);
    switch (i) {
        case PK_ATK:   return CGPointMake(L + W * (1581.0/1920), T + H * (605.0/1080));
        case PK_JUMP:  return CGPointMake(L + W * (1488.0/1920), T + H * (846.0/1080));
        case PK_HEAL:  return CGPointMake(L + W * (1804.0/1920), T + H * (308.0/1080));
        case PK_USE:   return CGPointMake(L + W * (1338.0/1920), T + H * (506.0/1080));
        case PK_OK:    return CGPointMake(L + W * (1420.0/1920), T + H * (85.0/1080));
        case PK_MINUS: return CGPointMake(L + W * (1360.0/1920), T + H * (85.0/1080));
        case PK_L:     return CGPointMake(L + W * (1632.0/1920), T + H * (355.0/1080));
        case PK_R:     return CGPointMake(L + W * (1819.0/1920), T + H * (720.0/1080));
        case PK_ZL:    return CGPointMake(L + W * (1816.0/1920), T + H * (476.0/1080));
        case PK_ZR:    return CGPointMake(L + W * (1767.0/1920), T + H * (954.0/1080));
        case PK_MENU:  return CGPointMake(L + W * 0.972, T + H * 0.055);
        default:       return CGPointMake(L + W * 0.5, T + H * 0.5);
    }
}
- (CGPoint)pkCenter:(int)i {
    [self pkLoadLayout];
    CGPoint c = [self pkDefaultCenter:i]; CGFloat u = self.u;
    return [self pkClamp:CGPointMake(c.x + pk_off[i][0] * u, c.y + pk_off[i][1] * u)
                  radius:[self pkRadius:i]];
}
- (CGFloat)pkRadius:(int)i {
    [self pkLoadLayout];
    CGFloat u = self.u * pk_scale * (pk_btn_scale[i] ? pk_btn_scale[i] : 1);
    switch (i) {
        // Literal B1 sizes (canvas units x 430/1080 / 2 = radius u).
        case PK_JUMP: return 44 * u;
        case PK_ATK: case PK_R: case PK_ZR: return 34 * u;
        case PK_USE: return 28 * u;
        case PK_L: case PK_ZL: return 25 * u;
        case PK_HEAL: return 22 * u;
        case PK_MENU: return 14 * u;
        case PK_OK: case PK_MINUS: return 12 * u;
        default: return 20 * u;
    }
}
- (CGPoint)pkDpadCenter {
    [self pkLoadLayout];
    CGRect s = self.corner; CGFloat u = self.u;
    return [self pkClamp:CGPointMake(CGRectGetMinX(s) + s.size.width * 0.165 + pk_dpad_off[0] * u,
                                     CGRectGetMinY(s) + s.size.height * 0.360 + pk_dpad_off[1] * u)
                  radius:[self pkDpadR]];
}
- (CGFloat)pkDpadR { [self pkLoadLayout]; return 30 * self.u * pk_scale * pk_dpad_scale; }
- (CGPoint)pkStickHome {
    [self pkLoadLayout];
    CGRect s = self.corner; CGFloat u = self.u;
    return [self pkClamp:CGPointMake(CGRectGetMinX(s) + s.size.width * (320.0/1920) + pk_stick_off[0] * u,
                                     CGRectGetMinY(s) + s.size.height * (795.0/1080) + pk_stick_off[1] * u)
                  radius:[self pkStickR]];
}
- (CGFloat)pkStickR { [self pkLoadLayout]; return 60 * self.u * pk_scale * pk_stick_scale; }
static CGPathRef pkCircle(CGPoint c, CGFloat r) {
    return CGPathCreateWithEllipseInRect(CGRectMake(c.x - r, c.y - r, 2 * r, 2 * r), NULL);
}
- (void)pkPlaceLabel:(CATextLayer *)t center:(CGPoint)c size:(CGFloat)fs {
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, fs, NULL);
    t.font = f; t.fontSize = fs;
    CGFloat h = CTFontGetAscent(f) + CTFontGetDescent(f) + CTFontGetLeading(f), w = fs * fmax(4.2, (CGFloat)((NSString *)t.string).length * 0.62);
    t.frame = CGRectMake(c.x - w / 2, c.y - h / 2, w, h);
    CFRelease(f);
}

- (void)pkPlaceBadge:(CAShapeLayer *)bg text:(CATextLayer *)t
              center:(CGPoint)c radius:(CGFloat)r {
    CGFloat u = self.u;
    CGFloat fs = fmax(8 * u, r * 0.42);  // scales with per-button/global resize
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, fs, NULL);
    t.font = f; t.fontSize = fs;
    CGFloat th = CTFontGetAscent(f) + CTFontGetDescent(f);
    CFRelease(f);
    CGFloat w = fs * (0.62 * (CGFloat)((NSString *)t.string).length + 0.62);
    CGFloat h = fs * 1.3;
    // Top-right corner overlapping the ring edge, as in Hamza's screenshot.
    CGPoint bc = CGPointMake(c.x + r * 0.74, c.y - r * 0.74);
    bc.x = fmin(fmax(bc.x, w / 2), fmax(w / 2, self.bounds.size.width - w / 2));
    bc.y = fmin(fmax(bc.y, h / 2), fmax(h / 2, self.bounds.size.height - h / 2));
    CGRect br = CGRectMake(bc.x - w / 2, bc.y - h / 2, w, h);
    CGPathRef bp = CGPathCreateWithRoundedRect(br, h * 0.34, h * 0.34, NULL);
    bg.path = bp; bg.shadowPath = bp; CGPathRelease(bp);
    bg.opacity = t.opacity = pk_opacity;
    t.frame = CGRectMake(br.origin.x, bc.y - th / 2, w, th);
}

// B1-style drawn icons (gold vector, no extracted assets, no names
// except MENU): sword=ATK arrow=JUMP plus=HEAL door=USE bag=OK
// map=Minus hands=L shield=ZL swirl=R dash-figure=ZR.
static void pkSeg(CGMutablePathRef p, CGPoint c, CGFloat r, CGFloat x1, CGFloat y1, CGFloat x2, CGFloat y2) {
    CGPathMoveToPoint(p, NULL, c.x + x1 * r, c.y + y1 * r);
    CGPathAddLineToPoint(p, NULL, c.x + x2 * r, c.y + y2 * r);
}
static void pkPoly(CGMutablePathRef p, CGPoint c, CGFloat r, const CGFloat *xy, int n) {
    CGPathMoveToPoint(p, NULL, c.x + xy[0] * r, c.y + xy[1] * r);
    for (int i = 1; i < n; i++) CGPathAddLineToPoint(p, NULL, c.x + xy[2*i] * r, c.y + xy[2*i+1] * r);
    CGPathCloseSubpath(p);
}
static CGPathRef pkIconPath(int i, CGPoint c, CGFloat rad) {
    CGFloat r = rad * 0.72;
    CGMutablePathRef p = CGPathCreateMutable();
    switch (i) {
    case PK_ATK: { static const CGFloat b[] = {-0.15,0.35, 0.42,-0.72, 0.72,-0.72, -0.02,0.48};
        pkPoly(p, c, r, b, 4); pkSeg(p,c,r,-0.48,0.18,0.18,0.72);
        pkSeg(p,c,r,-0.18,0.48,-0.58,0.82);
        CGPathAddEllipseInRect(p, NULL, CGRectMake(c.x-0.72*r, c.y+0.68*r, 0.24*r, 0.24*r)); break; }
    case PK_JUMP: { static const CGFloat b[] = {0,-0.85, 0.55,-0.15, 0.22,-0.15, 0.22,0.75, -0.22,0.75, -0.22,-0.15, -0.55,-0.15};
        pkPoly(p, c, r, b, 7); break; }
    case PK_HEAL: { static const CGFloat b[] = {-0.18,-0.75, 0.18,-0.75, 0.18,-0.18, 0.75,-0.18, 0.75,0.18, 0.18,0.18, 0.18,0.75, -0.18,0.75, -0.18,0.18, -0.75,0.18, -0.75,-0.18, -0.18,-0.18};
        pkPoly(p, c, r, b, 12); break; }
    case PK_USE:
        CGPathAddArc(p, NULL, c.x, c.y - 0.35*r, 0.5*r, M_PI, 0, NO);
        pkSeg(p,c,r,-0.5,-0.35,-0.5,0.78); pkSeg(p,c,r,0.5,-0.35,0.5,0.78);
        pkSeg(p,c,r,-0.65,0.78,0.65,0.78);
        CGPathAddEllipseInRect(p, NULL, CGRectMake(c.x+0.18*r, c.y+0.05*r, 0.16*r, 0.16*r)); break;
    case PK_OK: { static const CGFloat b[] = {-0.55,-0.25, 0.55,-0.25, 0.68,0.75, -0.68,0.75};
        pkPoly(p, c, r, b, 4);
        CGPathAddArc(p, NULL, c.x, c.y - 0.25*r, 0.35*r, M_PI, 0, NO);
        pkSeg(p,c,r,-0.6,0.12,0.6,0.12);
        CGPathAddRect(p, NULL, CGRectMake(c.x-0.14*r, c.y-0.02*r, 0.28*r, 0.3*r)); break; }
    case PK_MINUS: { static const CGFloat b[] = {-0.8,-0.55, -0.27,-0.75, 0.27,-0.55, 0.8,-0.75, 0.8,0.6, 0.27,0.8, -0.27,0.6, -0.8,0.8};
        pkPoly(p, c, r, b, 8); pkSeg(p,c,r,-0.27,-0.75,-0.27,0.6); pkSeg(p,c,r,0.27,-0.55,0.27,0.8);
        CGPathAddEllipseInRect(p, NULL, CGRectMake(c.x-0.6*r, c.y+0.2*r, 0.1*r, 0.1*r));
        CGPathAddEllipseInRect(p, NULL, CGRectMake(c.x+0.4*r, c.y+0.25*r, 0.1*r, 0.1*r)); break; }
    case PK_L:
        for (int m = -1; m <= 1; m += 2) {
            CGPathMoveToPoint(p, NULL, c.x + m*0.08*r, c.y - 0.8*r);
            CGPathAddLineToPoint(p, NULL, c.x + m*0.42*r, c.y - 0.45*r);
            CGPathAddLineToPoint(p, NULL, c.x + m*0.5*r, c.y + 0.25*r);
            CGPathAddLineToPoint(p, NULL, c.x + m*0.25*r, c.y + 0.8*r);
            CGPathAddLineToPoint(p, NULL, c.x + m*0.05*r, c.y + 0.55*r);
            for (int k = 0; k < 3; k++)
                pkSeg(p,c,r, m*(0.16+k*0.11), -0.55+k*0.08, m*(0.2+k*0.1), 0.05);
        } break;
    case PK_ZL: { static const CGFloat b[] = {0,-0.8, 0.62,-0.58, 0.62,0.05, 0.35,0.58, 0,0.85, -0.35,0.58, -0.62,0.05, -0.62,-0.58};
        pkPoly(p, c, r, b, 8); pkSeg(p,c,r,0,-0.65,0,0.68); pkSeg(p,c,r,-0.45,-0.25,0.45,-0.25); break; }
    case PK_R:
        for (int k = 0; k <= 90; k++) {
            double t = k / 90.0 * M_PI * 4.2, rr = r * (0.08 + 0.75 * k / 90.0);
            CGPoint q = CGPointMake(c.x + cos(t) * rr, c.y + sin(t) * rr);
            if (!k) CGPathMoveToPoint(p, NULL, q.x, q.y); else CGPathAddLineToPoint(p, NULL, q.x, q.y);
        } break;
    case PK_ZR:
        CGPathAddEllipseInRect(p, NULL, CGRectMake(c.x+0.25*r, c.y-0.85*r, 0.4*r, 0.4*r));
        pkSeg(p,c,r,0.35,-0.4,0.05,0.05); pkSeg(p,c,r,0.05,0.05,0.45,0.35); pkSeg(p,c,r,0.45,0.35,0.75,0.75);
        pkSeg(p,c,r,0.05,0.05,-0.35,0.3); pkSeg(p,c,r,-0.35,0.3,-0.7,0.15);
        pkSeg(p,c,r,0.2,-0.2,0.65,-0.05); pkSeg(p,c,r,0.2,-0.2,-0.25,0);
        pkSeg(p,c,r,-0.9,-0.45,-0.55,-0.45); pkSeg(p,c,r,-0.9,-0.05,-0.55,-0.05); pkSeg(p,c,r,-0.9,0.35,-0.55,0.35);
        break;
    default: break;
    }
    return p;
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
        CGPathRef ip = pkIconPath(i, c, r);
        pk_icon[i].path = ip; CGPathRelease(ip);
        pk_icon[i].lineWidth = fmax(1.2, r * 0.085);
        pk_icon[i].hidden = YES;  // literal sprite replaces drawn icon
        pk_img[i].frame = CGRectMake(c.x - r, c.y - r, 2 * r, 2 * r);
        pk_img[i].hidden = (i == PK_MENU);
        pk_img[i].opacity = pk_opacity;
        [self pkPlaceLabel:pk_lab[i] center:c size:(r > 28 * u ? 15 : 12) * u * (pk_btn_scale[i] ? pk_btn_scale[i] : 1)];
        [self pkPlaceBadge:pk_badge_bg[i] text:pk_badge[i] center:c radius:r];
    }
    // Small D-pad: four arm wedges around its centre.
    CGPoint dc = [self pkDpadCenter]; CGFloat dr = [self pkDpadR];
    static const CGFloat dx_[4] = {0, 1, 0, -1}, dy_[4] = {-1, 0, 1, 0};
    for (int i = 0; i < 4; i++) {
        CGPoint c = CGPointMake(dc.x + dx_[i] * dr * 0.62, dc.y + dy_[i] * dr * 0.62);
        CGPathRef p = pkCircle(c, dr * 0.42);
        pk_dpad[i].path = p; pk_dpad[i].shadowPath = p; CGPathRelease(p);
        CGFloat ar = dr * 0.42;
        CGMutablePathRef ap = CGPathCreateMutable();
        CGPathMoveToPoint(ap, NULL, c.x + dx_[i] * ar * 0.55, c.y + dy_[i] * ar * 0.55);
        CGPathAddLineToPoint(ap, NULL, c.x - dy_[i] * ar * 0.4 - dx_[i] * ar * 0.3, c.y + dx_[i] * ar * 0.4 - dy_[i] * ar * 0.3);
        CGPathAddLineToPoint(ap, NULL, c.x + dy_[i] * ar * 0.4 - dx_[i] * ar * 0.3, c.y - dx_[i] * ar * 0.4 - dy_[i] * ar * 0.3);
        CGPathCloseSubpath(ap);
        pk_dpad_icon[i].path = ap; CGPathRelease(ap);
        pk_dpad_icon[i].fillColor = [UIColor colorWithRed:0.91 green:0.75 blue:0.41 alpha:0.9].CGColor;
        pk_dpad_icon[i].strokeColor = NULL; pk_dpad_icon[i].opacity = pk_opacity;
    }
    for (int i = 0; i < 4; i++) { pk_dpad[i].hidden = !pk_editing; pk_dpad_icon[i].hidden = !pk_editing; }
    CGPoint home = pk_stick_active ? pk_stick_origin : [self pkStickHome];
    CGFloat sr = [self pkStickR];
    pk_stick_base_img.frame = CGRectMake(home.x - sr, home.y - sr, 2 * sr, 2 * sr);
    pk_stick_base_img.opacity = pk_opacity;
    [self pkPlaceBadge:pk_stick_badge_bg text:pk_stick_badge center:home radius:sr];
    CGPathRef rp = pkCircle(home, [self pkStickR]);
    pk_ring.path = rp; pk_ring.shadowPath = rp; CGPathRelease(rp);
    CGFloat k = 25 * u * pk_scale * pk_stick_scale;
    pk_knob.bounds = CGRectMake(0, 0, 2 * k, 2 * k);
    CGPathRef kp = pkCircle(CGPointMake(k, k), k);
    pk_knob.path = kp; pk_knob.shadowPath = kp; CGPathRelease(kp);
    pk_panel.hidden = pk_done_bg.hidden = pk_reset_bg.hidden = pk_all_bg.hidden = !pk_editing;
    pk_slider_track.hidden = pk_slider_knob.hidden = !pk_editing;
    pk_light_track.hidden = pk_light_knob.hidden = !pk_editing;
    if (pk_editing) {
        CGRect pr = [self pkPanelRect];
        CGPathRef pp = CGPathCreateWithRoundedRect(pr, 14 * u, 14 * u, NULL);
        pk_panel.path = pp; pk_panel.shadowPath = pp; CGPathRelease(pp);
        NSString *selName = pk_sel < 0 ? @"ALL" : pk_sel < PK_N ? pk_name[pk_sel]
                            : pk_sel == PK_N ? @"DPAD" : @"STICK";
        CGFloat selVal = pk_sel < 0 ? pk_scale : pk_sel < PK_N
            ? (pk_btn_scale[pk_sel] ? pk_btn_scale[pk_sel] : 1)
            : pk_sel == PK_N ? pk_dpad_scale : pk_stick_scale;
        pk_panel_lab.string = [NSString stringWithFormat:
            @"EDIT tap=select drag=move SIZE:%@ %.2f LIGHT %d%%",
            selName, selVal, (int)lrint(pk_opacity * 100)];
        [self pkPlaceLabel:pk_panel_lab center:CGPointMake(CGRectGetMidX(pr), pr.origin.y + 18 * u) size:13 * u];
        CGRect tr = [self pkSliderRect];
        CGPathRef tp = CGPathCreateWithRoundedRect(tr, 4 * u, 4 * u, NULL);
        pk_slider_track.path = tp; pk_slider_track.shadowPath = tp; CGPathRelease(tp);
        CGFloat lo = pk_sel < 0 ? 0.7 : 0.5, hi = pk_sel < 0 ? 1.5 : 1.8;
        CGFloat kx = tr.origin.x + (selVal - lo) / (hi - lo) * tr.size.width;
        CGPathRef kp2 = pkCircle(CGPointMake(kx, CGRectGetMidY(tr)), 13 * u);
        pk_slider_knob.path = kp2; pk_slider_knob.shadowPath = kp2; CGPathRelease(kp2);
        CGRect lr = [self pkLightRect];
        CGPathRef lp = CGPathCreateWithRoundedRect(lr, 4 * u, 4 * u, NULL);
        pk_light_track.path = lp; pk_light_track.shadowPath = lp; CGPathRelease(lp);
        CGFloat lx = lr.origin.x + (pk_opacity - 0.15) / 0.85 * lr.size.width;
        CGPathRef lk = pkCircle(CGPointMake(lx, CGRectGetMidY(lr)), 13 * u);
        pk_light_knob.path = lk; pk_light_knob.shadowPath = lk; CGPathRelease(lk);
        CGRect dr = [self pkDoneRect], rr = [self pkResetRect];
        CGPathRef dp = CGPathCreateWithRoundedRect(dr, 10 * u, 10 * u, NULL);
        pk_done_bg.path = dp; pk_done_bg.shadowPath = dp; CGPathRelease(dp);
        CGPathRef rp2 = CGPathCreateWithRoundedRect(rr, 10 * u, 10 * u, NULL);
        pk_reset_bg.path = rp2; pk_reset_bg.shadowPath = rp2; CGPathRelease(rp2);
        [self pkPlaceLabel:pk_done_lab center:CGPointMake(CGRectGetMidX(dr), CGRectGetMidY(dr)) size:14 * u];
        [self pkPlaceLabel:pk_reset_lab center:CGPointMake(CGRectGetMidX(rr), CGRectGetMidY(rr)) size:14 * u];
        CGRect ar = [self pkAllRect];
        CGPathRef ap = CGPathCreateWithRoundedRect(ar, 10 * u, 10 * u, NULL);
        pk_all_bg.path = ap; pk_all_bg.shadowPath = ap; CGPathRelease(ap);
        [self pkPlaceLabel:pk_all_lab center:CGPointMake(CGRectGetMidX(ar), CGRectGetMidY(ar)) size:14 * u];
    }
    [CATransaction commit];
    [self peakRefresh];
}
- (CGRect)pkPanelRect {
    CGFloat u = self.u, w = fmin(self.bounds.size.width * 0.62, 560 * u);
    return CGRectMake((self.bounds.size.width - w) / 2, CGRectGetMinY(self.safe) + 6 * u, w, 152 * u);
}
- (CGRect)pkSliderRect {
    CGRect pr = [self pkPanelRect]; CGFloat u = self.u;
    return CGRectMake(pr.origin.x + 24 * u, pr.origin.y + 42 * u, pr.size.width - 48 * u, 8 * u);
}
- (CGRect)pkLightRect {
    CGRect pr = [self pkPanelRect]; CGFloat u = self.u;
    return CGRectMake(pr.origin.x + 24 * u, pr.origin.y + 76 * u, pr.size.width - 48 * u, 8 * u);
}
- (CGRect)pkDoneRect {
    CGRect pr = [self pkPanelRect]; CGFloat u = self.u;
    return CGRectMake(CGRectGetMaxX(pr) - 116 * u, pr.origin.y + 104 * u, 92 * u, 34 * u);
}
- (CGRect)pkResetRect {
    CGRect pr = [self pkPanelRect]; CGFloat u = self.u;
    return CGRectMake(pr.origin.x + 24 * u, pr.origin.y + 104 * u, 92 * u, 34 * u);
}
- (CGRect)pkAllRect {
    CGRect pr = [self pkPanelRect]; CGFloat u = self.u;
    return CGRectMake(CGRectGetMidX(pr) - 46 * u, pr.origin.y + 104 * u, 92 * u, 34 * u);
}
- (void)peakRefresh {
    if (!pk_layers_ready) return;
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int i = 0; i < PK_N; i++) {
        BOOL on = pk_editing || ((pk_btn_bits >> pk_bit[i]) & 1);
        pk_key[i].fillColor = [UIColor colorWithRed:0.85 green:0.62 blue:0.35 alpha:on ? 0.22 : 0].CGColor;
        pk_lab[i].foregroundColor = [UIColor colorWithRed:0.92 green:0.70 blue:0.45 alpha:1].CGColor;
        pk_key[i].opacity = pk_lab[i].opacity = pk_icon[i].opacity = pk_opacity;
        pk_icon[i].strokeColor = [UIColor colorWithRed:0.91 green:0.75 blue:0.41 alpha:on ? 1 : 0.9].CGColor;
        BOOL sel = pk_editing && pk_sel == i;
        pk_key[i].strokeColor = sel ? [UIColor whiteColor].CGColor : NULL;
        pk_key[i].lineWidth = sel ? 3 : 0;
    }
    static const int db[4] = {B_UP, B_RIGHT, B_DOWN, B_LEFT};
    for (int i = 0; i < 4; i++) {
        BOOL on = (pk_dpad_bits >> db[i]) & 1;
        pk_dpad[i].fillColor = [UIColor colorWithRed:0.85 green:0.62 blue:0.35 alpha:on ? 0.38 : 0.10].CGColor;
        pk_dpad[i].opacity = pk_opacity;
        BOOL sel = pk_editing && pk_sel == PK_N;
        pk_dpad[i].strokeColor = sel ? [UIColor whiteColor].CGColor : NULL;
        pk_dpad[i].lineWidth = sel ? 3 : 0;
    }
    CGPoint home = pk_stick_active ? pk_stick_origin : [self pkStickHome];
    CGPoint o = CGPointZero;
    if (pk_stick_active) {
        o = CGPointMake(pk_stick_now.x - home.x, pk_stick_now.y - home.y);
        CGFloat d = hypot(o.x, o.y), R = [self pkStickR];
        if (d > R) { o.x *= R / d; o.y *= R / d; }
    }
    pk_knob.position = CGPointMake(home.x + o.x, home.y + o.y);
    CGFloat kr = 25 * self.u * pk_scale * pk_stick_scale;
    pk_stick_knob_img.frame = CGRectMake(home.x + o.x - kr, home.y + o.y - kr, 2 * kr, 2 * kr);
    pk_stick_knob_img.opacity = pk_opacity;
    BOOL ssel = pk_editing && pk_sel == PK_N + 1;
    pk_knob.fillColor = NULL;
    pk_ring.strokeColor = ssel ? [UIColor whiteColor].CGColor : NULL;
    pk_ring.lineWidth = ssel ? 3 : 0;
    pk_ring.opacity = pk_knob.opacity = pk_opacity;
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
    for (int i = 0; i < PK_N; i++) { pk_key[i].hidden = NO; pk_icon[i].hidden = YES; pk_img[i].hidden = (i == PK_MENU); }
    for (int i = 0; i < 4; i++) { pk_dpad[i].hidden = !pk_editing; pk_dpad_icon[i].hidden = !pk_editing; }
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
    if (pk_editing) { pk_btn_bits = pk_dpad_bits = 0; }
    uint64_t btn = 0, dpad = 0;
    for (UITouch *t in _owner) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == PK_C_BTN && !pk_editing) btn |= 1ull << (v >> 8);
        else if (c == PK_C_DPAD && !pk_editing) dpad |= [self pkDpadAt:[t locationInView:self]];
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
    if (pk_stick_active && !pk_editing) {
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
- (void)pkSetEditing:(BOOL)on {
    pk_editing = on;
    pk_stick_active = NO;
    [self pkRecompute];
    [self peakLayout];
    LOG("[peak-touch] edit %s scale=%.2f peak-touch-edit", on ? "on" : "off", pk_scale);
    if (!on) [self pkSaveLayout];
}
- (void)peakTouchesBegan:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        if (t.type == UITouchTypeIndirectPointer) continue;
        CGPoint p = [t locationInView:self];
        if (pk_editing) {
            if (CGRectContainsPoint(CGRectInset([self pkDoneRect], -8, -8), p)) { [self pkSetEditing:NO]; continue; }
            if (CGRectContainsPoint(CGRectInset([self pkAllRect], -8, -8), p)) {
                pk_sel = -1; [self peakLayout]; continue;
            }
            if (CGRectContainsPoint(CGRectInset([self pkResetRect], -8, -8), p)) {
                memset(pk_off, 0, sizeof pk_off);
                pk_dpad_off[0] = pk_dpad_off[1] = pk_stick_off[0] = pk_stick_off[1] = 0;
                pk_scale = 1; pk_opacity = 1; pk_sel = -1;
                for (int i = 0; i < PK_N; i++) pk_btn_scale[i] = 1;
                pk_dpad_scale = pk_stick_scale = 1;
                [[NSFileManager defaultManager] removeItemAtPath:[self pkLayoutPath] error:nil];
                LOG("[peak-touch] layout reset to default");
                [self peakLayout];
                continue;
            }
            if (CGRectContainsPoint(CGRectInset([self pkSliderRect], -14, -18), p)) {
                [_owner setObject:@(PK_C_SLIDER) forKey:t];
                [self pkSliderTo:p];
                continue;
            }
            if (CGRectContainsPoint(CGRectInset([self pkLightRect], -14, -18), p)) {
                [_owner setObject:@(PK_C_LIGHT) forKey:t];
                [self pkLightTo:p];
                continue;
            }
            int hit = [self pkButtonAt:p];
            if (hit >= 0) { pk_sel = hit; [_owner setObject:@(PK_C_EDIT | (uint64_t)hit << 8) forKey:t]; [self peakLayout]; continue; }
            if (dist(p, [self pkDpadCenter]) <= [self pkDpadR] * 1.3) {
                pk_sel = PK_N; [_owner setObject:@(PK_C_EDIT | (uint64_t)PK_N << 8) forKey:t]; [self peakLayout]; continue;
            }
            if (dist(p, [self pkStickHome]) <= [self pkStickR] * 1.3) {
                pk_sel = PK_N + 1; [_owner setObject:@(PK_C_EDIT | (uint64_t)(PK_N + 1) << 8) forKey:t]; [self peakLayout]; continue;
            }
            continue;
        }
        int hit = [self pkButtonAt:p];
        if (hit >= 0) {
            [_owner setObject:@(PK_C_BTN | (uint64_t)pk_bit[hit] << 8) forKey:t];
            if (hit == PK_MINUS) {   // long-press map icon: open the touch editor (edit-trigger-map)
                int gen = ++pk_menu_gen;
                __weak typeof(self) weak = self;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)),
                               dispatch_get_main_queue(), ^{
                    typeof(self) self = weak;
                    if (self && gen == pk_menu_gen && !pk_editing &&
                        [_owner objectForKey:t]) { LOG("[peak-touch] edit-trigger-map"); [self pkSetEditing:YES]; }
                });
            }
            continue;
        }
        if (pk_editing && dist(p, [self pkDpadCenter]) <= [self pkDpadR] * 1.3) {
            [_owner setObject:@(PK_C_DPAD) forKey:t];
            continue;
        }
        CGRect b = self.bounds;
        if (!pk_stick_active && ((p.x < b.size.width * 0.42 && p.y > b.size.height * 0.42) || dist(p, [self pkStickHome]) <= [self pkStickR] * 1.6)) {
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
- (void)pkSliderTo:(CGPoint)p {
    CGRect tr = [self pkSliderRect];
    CGFloat f = fmin(1, fmax(0, (p.x - tr.origin.x) / tr.size.width));
    if (pk_sel < 0) pk_scale = 0.7 + f * 0.8;
    else {
        CGFloat v = 0.5 + f * 1.3;
        if (pk_sel < PK_N) pk_btn_scale[pk_sel] = v;
        else if (pk_sel == PK_N) pk_dpad_scale = v;
        else pk_stick_scale = v;
    }
    [self peakLayout];
}
- (void)pkLightTo:(CGPoint)p {
    CGRect tr = [self pkLightRect];
    CGFloat f = fmin(1, fmax(0, (p.x - tr.origin.x) / tr.size.width));
    pk_opacity = 0.15 + f * 0.85;
    [self peakLayout];
}
- (void)peakTouchesMoved:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff); CGPoint p = [t locationInView:self];
        if (c == PK_C_STICK) pk_stick_now = p;
        else if (c == PK_C_SLIDER) [self pkSliderTo:p];
        else if (c == PK_C_LIGHT) [self pkLightTo:p];
        else if (c == PK_C_EDIT) {
            int idx = (int)(v >> 8); CGFloat u = self.u;
            if (idx < PK_N) {
                CGPoint d = [self pkDefaultCenter:idx];
                pk_off[idx][0] = fmin(320, fmax(-320, (p.x - d.x) / u));
                pk_off[idx][1] = fmin(320, fmax(-320, (p.y - d.y) / u));
            } else if (idx == PK_N) {
                CGRect s = self.corner;
                pk_dpad_off[0] = (p.x - CGRectGetMinX(s)) / u - 158;
                pk_dpad_off[1] = (p.y - CGRectGetMaxY(s)) / u + 222;
            } else {
                CGRect s = self.corner;
                pk_stick_off[0] = (p.x - CGRectGetMinX(s)) / u - 96;
                pk_stick_off[1] = (p.y - CGRectGetMaxY(s)) / u + 78;
            }
            [self peakLayout];
        }

    }
    [self pkRecompute];
}
- (void)peakEndTouches:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == PK_C_STICK) { pk_stick_active = NO; [self pkInputLog:"stick end"]; }
        if (c == PK_C_BTN) pk_menu_gen++;
        if (c == PK_C_EDIT || c == PK_C_SLIDER || c == PK_C_LIGHT) [self pkSaveLayout];

        [_owner removeObjectForKey:t]; [_faceOf removeObjectForKey:t];
    }
    [self pkRecompute];
    [self peakLayout];
}
