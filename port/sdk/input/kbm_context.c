#include "port_input.h"

#define ROLE(c) (1u << k_kbm_##c)
#define PLAY (ROLE(gameplay) | ROLE(vehicle) | ROLE(forge_player))
#define UI (ROLE(main_menu) | ROLE(menu) | ROLE(scoreboard))
#define NAV (UI | ROLE(guide))
#define FIELD ROLE(guide_text)
#define CAMERA (ROLE(editor_camera) | ROLE(theater))
#define EDIT (ROLE(monitor) | ROLE(editor_camera))
#define WORLD (PLAY | EDIT | ROLE(theater))
#define ACTION(a) (1u << PORT_HALO_##a)

// Direct button readers include the Forge simulation, the UI event manager and both
// film directors. Monitor rotation, rise and descend instead go through player_action.
static const struct {
    unsigned roles;
    int code;
    unsigned controls, actions;
} fixed[] = {
    { WORLD | NAV | FIELD, k_port_key_home, PORT_XINPUT_GUIDE, 0 },
    { WORLD | NAV, k_port_key_grave, PORT_XINPUT_GUIDE, 0 },
    { ROLE(main_menu) | EDIT | ROLE(theater), k_port_key_escape, PORT_XINPUT_START, 0 },
    { WORLD | UI, k_port_key_f1, PORT_XINPUT_START, 0 },
    { EDIT | ROLE(theater) | UI, k_port_key_tab, PORT_XINPUT_BACK, 0 },
    { ROLE(menu) | ROLE(scoreboard) | ROLE(guide) | FIELD, k_port_key_escape, PORT_XINPUT_B, 0 },
    { FIELD, k_port_key_backspace, PORT_XINPUT_X, 0 },
    { FIELD, k_port_key_tab, PORT_XINPUT_RIGHT_SHOULDER, 0 },
    { NAV, k_port_key_backspace, PORT_XINPUT_B, 0 },
    { NAV | FIELD, k_port_key_return, PORT_XINPUT_A, 0 },
    { NAV, k_port_key_space, PORT_XINPUT_A, 0 },
    { UI | EDIT | ROLE(theater), k_port_key_x, PORT_XINPUT_X, 0 },
    { NAV, k_port_key_y, PORT_XINPUT_Y, 0 },
    { NAV, k_port_key_q, PORT_XINPUT_LEFT_SHOULDER, 0 },
    { NAV, k_port_key_e, PORT_XINPUT_RIGHT_SHOULDER, 0 },
    { NAV | FIELD, k_port_key_pageup, k_kbm_lt, 0 },
    { NAV | FIELD, k_port_key_pagedown, k_kbm_rt, 0 },
    { NAV | FIELD, k_port_key_up, PORT_XINPUT_DPAD_UP, 0 },
    { NAV | FIELD, k_port_key_down, PORT_XINPUT_DPAD_DOWN, 0 },
    { NAV | FIELD, k_port_key_left, PORT_XINPUT_DPAD_LEFT, 0 },
    { NAV | FIELD, k_port_key_right, PORT_XINPUT_DPAD_RIGHT, 0 },
    { UI, PORT_KBM_WHEEL_UP, PORT_XINPUT_DPAD_UP, 0 },
    { UI, PORT_KBM_WHEEL_DOWN, PORT_XINPUT_DPAD_DOWN, 0 },
    { NAV, k_port_key_w, PORT_XINPUT_DPAD_UP, 0 },
    { EDIT | ROLE(theater), k_port_key_w, k_kbm_forward, 0 },
    { NAV, k_port_key_s, PORT_XINPUT_DPAD_DOWN, 0 },
    { EDIT | ROLE(theater), k_port_key_s, k_kbm_back, 0 },
    { NAV, k_port_key_a, PORT_XINPUT_DPAD_LEFT, 0 },
    { EDIT | ROLE(theater), k_port_key_a, k_kbm_left, 0 },
    { NAV, k_port_key_d, PORT_XINPUT_DPAD_RIGHT, 0 },
    { EDIT | ROLE(theater), k_port_key_d, k_kbm_right, 0 },

    { ROLE(forge_player) | EDIT, k_port_key_b, PORT_XINPUT_DPAD_UP, 0 },
    { EDIT, PORT_KBM_MOUSE(k_port_mouse_left), PORT_XINPUT_A, 0 },
    { EDIT, k_port_key_delete, PORT_XINPUT_Y, 0 },
    { EDIT, k_port_key_backspace, PORT_XINPUT_Y, 0 },
    { EDIT, k_port_key_r, PORT_XINPUT_B, 0 }, // hold to release a placement
    { ROLE(monitor), PORT_KBM_MOUSE(k_port_mouse_right), 0, ACTION(FIRE) },
    { ROLE(monitor), k_port_key_space, 0, ACTION(RISE) },
    { ROLE(monitor), k_port_key_lctrl, 0, ACTION(DESCEND) },
    { ROLE(monitor), k_port_key_insert, k_kbm_repeat_placement, 0 },
    { ROLE(monitor), k_port_key_lshift, k_kbm_boost, ACTION(FIRE_LEFT) },
    { ROLE(monitor), k_port_key_z, k_kbm_rotation_lock, 0 },
    { ROLE(monitor), k_port_key_lalt, k_kbm_precision, 0 },
    { ROLE(monitor), PORT_KBM_WHEEL_UP, k_kbm_forward, 0 },
    { ROLE(monitor), PORT_KBM_WHEEL_DOWN, k_kbm_back, 0 },

    { CAMERA, k_port_key_space, PORT_XINPUT_RIGHT_SHOULDER, 0 },
    { CAMERA, k_port_key_lctrl, PORT_XINPUT_LEFT_SHOULDER, 0 },
    { CAMERA, k_port_key_lshift, k_kbm_lt, 0 },
    { CAMERA, k_port_key_lalt, PORT_XINPUT_LEFT_THUMB, 0 },
    { CAMERA, k_port_key_z, PORT_XINPUT_RIGHT_THUMB, 0 },
    { ROLE(theater), k_port_key_p, PORT_XINPUT_A, 0 },
    { ROLE(theater), k_port_key_f, k_kbm_rt, 0 },
    { ROLE(theater), k_port_key_q, PORT_XINPUT_DPAD_LEFT, 0 },
    { ROLE(theater), k_port_key_e, PORT_XINPUT_DPAD_RIGHT, 0 },
    { ROLE(theater), k_port_key_left, PORT_XINPUT_DPAD_UP, 0 },
    { ROLE(theater), k_port_key_right, PORT_XINPUT_DPAD_DOWN, 0 },
    { ROLE(theater), k_port_key_c, PORT_XINPUT_Y, 0 },
    { ROLE(theater), k_port_key_h, PORT_XINPUT_B, 0 },
};

unsigned port_kbm_guide_button(enum e_kbm_context context, int code)
{
    if (!port_kbm_guide_context(context)) return 0;
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i)
        if ((fixed[i].roles & (1u << context)) && fixed[i].code == code)
            return fixed[i].controls;
    return 0;
}

int port_kbm_guide_key(enum e_kbm_context context, unsigned button)
{
    if (!port_kbm_guide_context(context)) return PORT_KBM_NONE;
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i)
        if ((fixed[i].roles & (1u << context)) && fixed[i].controls == button)
            return fixed[i].code;
    return PORT_KBM_NONE;
}

// A literal pad glyph in gameplay names its default action. The keyboard sends that
// action after controller presets are applied, without injecting a second pad button.
static unsigned prompt_controls(enum e_kbm_context context, const port_kbm_mapping *key)
{
    unsigned controls = key->controls & (k_kbm_right * 2 - 1);
    if (controls & PORT_XINPUT_GUIDE)
        return PORT_XINPUT_GUIDE;
    if (port_kbm_uses_bindings(context)) {
        static const unsigned buttons[] = {
            [PORT_HALO_JUMP] = PORT_XINPUT_A, [PORT_HALO_SWITCH_GRENADE] = PORT_XINPUT_LEFT_SHOULDER,
            [PORT_HALO_SWITCH_WEAPON] = PORT_XINPUT_Y, [PORT_HALO_ACTION_RELOAD] = PORT_XINPUT_RIGHT_SHOULDER,
            [PORT_HALO_MELEE] = PORT_XINPUT_B, [PORT_HALO_USE_EQUIPMENT] = PORT_XINPUT_X,
            [PORT_HALO_THROW_GRENADE] = k_kbm_lt, [PORT_HALO_FIRE] = k_kbm_rt, [PORT_HALO_FIRE_LEFT] = k_kbm_lt,
            [PORT_HALO_CROUCH] = PORT_XINPUT_LEFT_THUMB, [PORT_HALO_ZOOM] = PORT_XINPUT_RIGHT_THUMB,
        };
        for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i)
            if (key->actions & (1u << i))
                controls |= buttons[i];
    } else if (context == k_kbm_monitor) {
        if (key->actions & ACTION(FIRE)) controls |= k_kbm_rt;
        if (key->actions & ACTION(FIRE_LEFT)) controls |= k_kbm_lt;
        if (key->actions & ACTION(RISE)) controls |= PORT_XINPUT_RIGHT_SHOULDER;
        if (key->actions & ACTION(DESCEND)) controls |= PORT_XINPUT_LEFT_SHOULDER;
    }
    return controls;
}

static int bound_key(int action, int code, const port_kbm_mapping *layout)
{
    if (code == PORT_KBM_WHEEL) {
        if ((layout[PORT_KBM_WHEEL_UP].bindings & layout[PORT_KBM_WHEEL_DOWN].bindings) & (1u << action))
            return code;
    } else if (code > 0 && code < PORT_KBM_WHEEL && (layout[code].bindings & (1u << action)) &&
               !(layout[code].controls & PORT_XINPUT_GUIDE))
        return code;
    return PORT_KBM_NONE;
}

int port_kbm_context_action_key(int action, const port_kbm_bindings *bindings, const port_kbm_mapping *layout)
{
    if ((unsigned)action >= PORT_KBM_ACTION_COUNT)
        return PORT_KBM_NONE;
    for (int slot = 0; slot < PORT_KBM_BINDS; ++slot) {
        int code = bound_key(action, bindings->codes[action][slot], layout);
        if (code) return code;
    }
    return PORT_KBM_NONE;
}

static int key_matches_control(enum e_kbm_context context, int code, unsigned control, const port_kbm_mapping *layout)
{
    if (code == PORT_KBM_WHEEL)
        return prompt_controls(context, &layout[PORT_KBM_WHEEL_UP]) == control &&
               prompt_controls(context, &layout[PORT_KBM_WHEEL_DOWN]) == control;
    return code && prompt_controls(context, &layout[code]) == control;
}

int port_kbm_context_button_key(enum e_kbm_context context, unsigned control,
    const port_kbm_bindings *bindings, const port_kbm_mapping *layout)
{
    if ((unsigned)context >= k_kbm_context_count || !control || (control & (control - 1)))
        return PORT_KBM_NONE;
    // Raw bumper glyphs can mean hold to interact, which tap-only Reload cannot do.
    // For LT in a seat, prefer Boost over the grenade action.
    int preferred = control == PORT_XINPUT_RIGHT_SHOULDER ? PORT_KBM_ACTION :
                    control == k_kbm_lt ? PORT_KBM_VEHICLE_BOOST : -1;
    int code = port_kbm_context_action_key(preferred, bindings, layout);
    if (key_matches_control(context, code, control, layout))
        return code;
    for (int slot = 0; slot < PORT_KBM_BINDS; ++slot) {
        for (int action = 0; action < PORT_KBM_ACTION_COUNT; ++action) {
            code = bound_key(action, bindings->codes[action][slot], layout);
            if (key_matches_control(context, code, control, layout))
                return code;
        }
    }
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
        int code = fixed[i].code;
        if ((fixed[i].roles & (1u << context)) && prompt_controls(context, &layout[code]) == control)
            return code;
    }
    return PORT_KBM_NONE;
}

static void bind_code(port_kbm_mapping *map, int action)
{
    static const unsigned directions[] = { k_kbm_forward, k_kbm_back, k_kbm_left, k_kbm_right };
    map->bindings |= 1u << action;
    if (port_kbm_action_role(action) == PORT_KBM_ROLE_AXIS)
        map->controls |= directions[action - PORT_KBM_MOVE_FORWARD];
    else {
        map->controls |= port_kbm_action_controller_button(action);
        map->actions |= port_kbm_action_halo(action);
        if (port_kbm_action_role(action) == PORT_KBM_ROLE_BUTTON)
            map->hold |= port_kbm_action_halo(action);
    }
}

void port_kbm_build_layout(enum e_kbm_context context, unsigned weapon_context, const port_kbm_bindings *bindings,
    port_kbm_mapping layout[PORT_KBM_CODE_COUNT])
{
    __builtin_memset(layout, 0, sizeof(*layout) * PORT_KBM_CODE_COUNT);
    unsigned role = 1u << context;
    for (int a = 0; a < PORT_KBM_ACTION_COUNT; ++a) {
        int inherit = port_kbm_uses_bindings(context) || ((role & EDIT) && a == PORT_KBM_DPAD_UP)
            || (context == k_kbm_scoreboard && a == PORT_KBM_SCOREBOARD);
        if (!inherit || !(port_kbm_action_contexts(a) & weapon_context))
            continue;
        // Zoom and Vehicle Boost on one input: only the one this context wants presses it
        const int partner = a == PORT_KBM_ZOOM ? PORT_KBM_VEHICLE_BOOST : a == PORT_KBM_VEHICLE_BOOST ? PORT_KBM_ZOOM : -1;
        const int yields = partner >= 0 && (port_kbm_action_contexts(partner) & weapon_context) &&
                           port_kbm_shared_loser(a, weapon_context);
        for (int i = 0; i < PORT_KBM_BINDS; ++i) {
            int code = bindings->codes[a][i];
            if (yields && code != PORT_KBM_NONE &&
                (bindings->codes[partner][0] == code || bindings->codes[partner][1] == code))
                continue;
            if (code == PORT_KBM_WHEEL) {
                bind_code(&layout[PORT_KBM_WHEEL_UP], a);
                bind_code(&layout[PORT_KBM_WHEEL_DOWN], a);
            } else if (code > 0 && code < PORT_KBM_CODE_COUNT)
                bind_code(&layout[code], a);
        }
    }
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
        if (!(fixed[i].roles & role))
            continue;
        port_kbm_mapping *map = &layout[fixed[i].code];
        // The Guide button is system-wide. A gameplay rebind wins over a convenience
        // alias in Spartan mode. The Monitor always keeps its dedicated editing controls.
        if (fixed[i].controls == PORT_XINPUT_GUIDE) {
            map->controls |= PORT_XINPUT_GUIDE;
        } else if ((role & EDIT) || (!map->controls && !map->actions)) {
            map->bindings = 0;
            map->controls = fixed[i].controls;
            map->actions = map->hold = fixed[i].actions;
        }
    }
}
