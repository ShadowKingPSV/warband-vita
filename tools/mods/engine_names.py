"""Mesh names the engine uses by itself (meshtrim.py never drops these).

ENGINE_MESHES: every Native / Gekokujo / Nordlar mesh name (or family root) that also
appears as a string in the Android 1.071 engine (libMBExpMobile.so, `strings -n 3`,
lower case), plus 'track' and 'sun_core' from the first Gekokujo review. Names only;
no game data.
ENGINE_PREFIXES: name prefixes kept as a whole (UI, menu pictures, banners, flags,
tableaus: often picked by number or built from strings at run time).
ENGINE_BRF_FILES: BRF files kept whole (UI, gamepad art, world map trees, skyboxes).
"""

ENGINE_MESHES = frozenset("""
    arrow_left arrow_right battle_icon battle_track button1_down button1_hl button1_up
    button5_down button5_hl button5_up button_drop button_drop_child button_drop_child_clicked
    button_drop_child_hl button_drop_clicked button_drop_hl cb_ui_comp_arrow_l_d
    cb_ui_comp_arrow_l_hl cb_ui_comp_arrow_l_p cb_ui_comp_arrow_r_d cb_ui_comp_arrow_r_hl
    cb_ui_comp_arrow_r_p cb_ui_title_panel ch_meet_plain_a character_window
    character_window_shadow checkbox_off checkbox_on compass conversation_window crosshair_left
    crosshair_right crosshair_up def_trousers dlg_button dlg_button_down edit_cursor entry_arrow
    face_gen_window facegen_board flying_missile frame_corner_a frame_corner_b frame_corner_c
    frame_corner_d g_buttons_b g_buttons_lb g_buttons_rb g_buttons_x g_buttons_y game_log_window
    handle_hor inv_slot inventory_equipment_panel inventory_window_b inventory_window_hinge
    left_arrow left_arrow_down left_arrow_hl load_menu_back_a load_screen_2 load_window
    longer_button longer_button_down main_menu_nord map_bar medium_button medium_button_down
    meeting_window message_window mp_dedicated_server mp_frame_a_h mp_frame_a_v mp_ico_gold
    mp_imgame_scrollbutton_down mp_imgame_scrollbutton_mid mp_imgame_scrollbutton_up
    mp_imgame_scrollrail_bottom mp_imgame_scrollrail_mid mp_imgame_scrollrail_up
    mp_inventory_button mp_server_lock mp_server_vac mp_table_arrow_down mp_table_arrow_up
    mp_ui_bg mp_ui_order_button mp_ui_profile note_window options_window party_button
    party_button_down party_member_button party_member_button_pressed party_window_b
    physics_capsule physics_cylinder_detailed physics_sphere physics_sphere_detailed progressbar
    progressbar_handle prtcl_drop quests_window restore_game_panel restore_game_panel_down
    right_arrow right_arrow_down right_arrow_hl sample_flare scrollbar_new_dark
    scrollbar_new_light scrollbar_new_mid short_button short_button_down slidebar_new_dark
    slidebar_new_light slidebar_new_mid slider_hor small_arrow_down small_arrow_down_clicked
    small_arrow_down_hl small_arrow_up small_arrow_up_clicked small_arrow_up_hl
    status_background_horse status_background_player status_health_bar status_shield_100
    status_shield_20 status_shield_40 status_shield_60 status_shield_80 sun sun_core
    talk_relation_bar talk_reln_pointer text_box_border_l text_box_border_m text_box_border_r
    text_box_cursor track troop_label_banner_hl tutorial_flag_yellow ui_control_hl
    ui_control_off ui_control_on ui_general_op_hl ui_general_op_off ui_general_op_on
    ui_options_bg ui_server_filter_button ui_server_filter_panel ui_video_op_hl ui_video_op_off
    ui_video_op_on warband_cursor_gamepad warrider_logo white_plane
""".split())

ENGINE_PREFIXES = ('ui_', 'mp_ui', 'pic_', 'bt_', 'main_menu', 'loading', 'cursor', 'mouse', 'button',
                   'tableau', 'flag_', 'banner', 'physics_',
                   # world map trees: the engine builds map_tree_a.. from module.ini counts
                   'map_tree_', 'snow_tree_', 'steppe_tree_', 'desert_tree_')

ENGINE_BRF_FILES = frozenset({'uimeshes', 'user_interface_b', 'user_interface_c', 'ui_server_filter',
                              'warband_gamepad_cursors', 'gamepad_buttons', 'gamepad_layout',
                              'map_tree_meshes', 'skyboxes'})

# Material names the engine binary holds (same method as ENGINE_MESHES; textures.py keeps
# their textures out of the "unused" budget tier).
ENGINE_MATERIALS = frozenset("""
    agent_name button_drop character_window compass default escape_menu face_gen_window gamepad_layout
    grass_no_shadow load_menu_back_a load_screen_2 main_menu_nord map_bridge map_desert map_foam
    map_legend map_legend_outline map_mountain map_mountain_forest map_ocean map_plain map_reverse_foam
    map_river map_shore map_snow map_steppe map_track map_trees matte mp_ui_bg mp_ui_profile note_window
    quests_window river river_mud shadow_default snow troop_label_banner_hl ui_cursor ui_font
    ui_font_background ui_font_outline ui_gadgets_add_nodepth ui_gadgets_nodepth ui_item_shadow
    ui_options ui_server_filter vertex_color_add_mat vertex_color_blend_mat warrider_logo
""".split())
