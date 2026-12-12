// Shared by both loaders. Each provides module_find_export and the loaded module list.
void *guest_next_sym(const void *caller, const char *name) {
    void *symbol = NULL;
    pthread_rwlock_rdlock(&g_modules_mu);
    module_t *from = module_of(caller);
    int i = 0;
    while (i < g_nloaded && g_loaded[i] != from) i++;
    // Horizon walks auto-loaded modules followed by manually loaded ones, starting after the caller's module.
    for (int next = i + 1; next < g_nloaded; next++) {
        module_t *m = g_loaded[next];
        const Elf64_Sym *s = module_find_export(m, name);
        if (s) { symbol = m->base + s->st_value; break; }
    }
    pthread_rwlock_unlock(&g_modules_mu);
    return symbol;
}

static int subsdk_index(const char *name) {
    if (strncmp(name, "subsdk", 6) || !name[6]) return -1;
    for (const char *p = name + 6; *p; p++) if (*p < '0' || *p > '9') return -1;
    return atoi(name + 6);
}
int dm_sdk_modules(module_t **out, int max) {
    int n = 0;
    for (int i = 0; i < g_nmod && n < max; i++) if (!strcmp(g_mod[i].name, "sdk")) out[n++] = &g_mod[i];
    int first_sub = n;
    for (int i = 0; i < g_nmod && n < max; i++) {
        int idx = subsdk_index(g_mod[i].name);
        if (idx < 0) continue;
        int pos = n++;
        while (pos > first_sub && subsdk_index(out[pos - 1]->name) > idx) { out[pos] = out[pos - 1]; pos--; }
        out[pos] = &g_mod[i];
    }
    return n;
}

// SDK major version, from the version string the SDK's libraries keep in the SDK modules' read-only data ("NintendoSDK_nnSdk-10_4_0"; SDK 12 spells it NintendoSdk_;
// Switch 2 SDKs name a variant first: "NintendoSdk_nnSdk-Generic_20_5_19", Donkey Kong Bananza).
// Behaviour that follows the SDK version is decided by it (the NVN API version, the shared-font layout), not by the game profile. 0 = no SDK module or no version string
int dm_sdk_major(void) {
    static int major = -1;
    if (major >= 0) return major;
    major = 0;
    module_t *ms[16]; int nms = dm_sdk_modules(ms, 16);
    for (int i = 0; i < nms && !major; i++) {
        const char *b = (const char *)ms[i]->base + ms[i]->ro_off, *e = (const char *)ms[i]->base + ms[i]->key_page_off;   // read-only data, data and bss
        for (const char *p = b; (p = memmem(p, (size_t)(e - p), "_nnSdk-", 7)); p += 7) {
            if (p - b < 11 || strncasecmp(p - 11, "NintendoSDK", 11)) continue;
            const char *v = p + 7;
            while (v < e && ((*v >= 'A' && *v <= 'Z') || (*v >= 'a' && *v <= 'z'))) v++;   // a variant name ("Generic") and its '_'
            if (v > p + 7 && v < e && *v == '_') v++;
            if (v < e && *v >= '0' && *v <= '9') { major = atoi(v); LOG("sdk: NintendoSDK nnSdk-%.20s (major %d, in %s)", p + 7, major, ms[i]->name); break; }
        }
    }
    if (!major) LOG("[RED] sdk: no SDK version string in the SDK modules; SDK-dependent behaviour takes the newer SDKs' side");
    return major;
}

// Decode ShowKeyboardArg.workBuf's byte offset from one of the SDK's initial-text helpers (SetInitialText / SetInitialTextUtf8).
// Both functions write initialStringOffset (+0x3c0) and initialStringLength (+0x3c4) through the same ShowKeyboardArg* register,
// then load workBuf with a 64-bit unsigned-offset LDR from that register at an offset >= 0x3c8 (verified across 162 SDK binaries,
// SDK 1.3.1–22.2.8: +0x3e0 on SDK 1, +0x400 on SDK 3–5, +0x4d0 on SDK 6–16, +0x518 on SDK 18–22). Returns 0 if ambiguous or unrecognized.
static size_t swkbd_fn_workbuf_offset(const module_t *m, const Elf64_Sym *s) {
    if (!s || !s->st_shndx || (s->st_value & 3) || s->st_size < 16 || s->st_size > 0x1000 ||
        s->st_value > m->text_end || s->st_size > m->text_end - s->st_value) return 0;
    size_t n = (size_t)(s->st_size / 4);
    int reg_off = -1, reg_len = -1;
    for (size_t i = 0; i < n; i++) {
        uint32_t w; memcpy(&w, m->base + s->st_value + i * 4, sizeof w);
        if ((w & 0xFFC00000u) != 0xB9000000u) continue;   // str wRt, [xRn, #imm]
        int rn = (int)((w >> 5) & 31u);
        if (rn == 31) continue;
        size_t imm = (size_t)((w >> 10) & 0xFFFu) * 4;
        if (imm == 0x3c0) { if (reg_off >= 0 && reg_off != rn) return 0; reg_off = rn; }
        else if (imm == 0x3c4) { if (reg_len >= 0 && reg_len != rn) return 0; reg_len = rn; }
    }
    if (reg_off < 0 || reg_off != reg_len) return 0;
    size_t work_off = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t w; memcpy(&w, m->base + s->st_value + i * 4, sizeof w);
        if ((w & 0xFFC00000u) != 0xF9400000u) continue;   // ldr xRt, [xRn, #imm]
        if ((int)((w >> 5) & 31u) != reg_off) continue;
        size_t imm = (size_t)((w >> 10) & 0xFFFu) * 8;
        if (imm < 0x3c8 || imm > 0x1000) continue;
        if (work_off && work_off != imm) return 0;
        work_off = imm;
    }
    return work_off;
}

size_t dm_sdk_swkbd_workbuf_offset(void) {
    static const char k_set_u16[] = "_ZN2nn5swkbd14SetInitialTextEPNS0_15ShowKeyboardArgEPKDs";
    static const char k_set_u8[] = "_ZN2nn5swkbd18SetInitialTextUtf8EPNS0_15ShowKeyboardArgEPKc";
    module_t *ms[16]; int nms = dm_sdk_modules(ms, 16);
    for (int i = 0; i < nms; i++) {
        module_t *m = ms[i];
        if (!m->base || !m->symtab || !m->strtab || m->nsym < 2 || !m->text_end) continue;
        const Elf64_Sym *s16 = module_find_export(m, k_set_u16);
        const Elf64_Sym *s8 = module_find_export(m, k_set_u8);
        if (!s16 && !s8) continue;
        size_t o16 = s16 ? swkbd_fn_workbuf_offset(m, s16) : 0;
        size_t o8 = s8 ? swkbd_fn_workbuf_offset(m, s8) : 0;
        if (s16 && s8) return o16 && o16 == o8 ? o16 : 0;
        return o16 ? o16 : o8;
    }
    return 0;
}
