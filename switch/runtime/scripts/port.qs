; The port's own scripts (tools/qbc.py, load_script() in thug.cpp).
; A script of the game that one here replaces goes on as port_<its name>.
; LaunchScriptDebugger does nothing in the game; port_command() in thug.cpp stands in for it.

; ---- One press saves: into the file that the story was last loaded from or saved to ----

script launch_pause_menu_save_game_sequence
 LaunchScriptDebugger quick_next
 Goto port_launch_pause_menu_save_game_sequence
endscript
script launch_options_menu_save_game_sequence
 LaunchScriptDebugger quick_next
 Goto port_launch_options_menu_save_game_sequence
endscript
script launch_beat_goal_save_game_sequence
 LaunchScriptDebugger quick_next
 Goto port_launch_beat_goal_save_game_sequence
endscript

; "Retry" after an error, and "Save As New": the list of files
script retry_launch_pause_menu_save_game_sequence
 memcard_menus_cleanup
 Goto port_launch_pause_menu_save_game_sequence
endscript
script retry_launch_options_menu_save_game_sequence
 memcard_menus_cleanup
 Goto port_launch_options_menu_save_game_sequence
endscript
script retry_launch_beat_goal_save_game_sequence
 memcard_menus_cleanup
 Goto port_launch_beat_goal_save_game_sequence
endscript

script launch_files_menu
 if GotParam save
  if LaunchScriptDebugger quick_now filetype = %filetype
   if MemCardFileExists name = %quick_name type = %filetype
    UnloadAnimsAndCreateMemCardPools
    Goto save params = { filename = %quick_name file_type = %filetype overwrite = { userfilename = %quick_name type = %filetype } }
   endif
  endif
 endif
 LaunchScriptDebugger quick_off
 Goto port_launch_files_menu params = <...>
endscript

script mcmess_OverwriteSuccessful
 if LaunchScriptDebugger quick_done
  port_corner_text text = 'Saved'
  Goto DoneScript params = <...>
 endif
 Goto port_mcmess_OverwriteSuccessful params = <...>
endscript

script make_sprite_menu_item
 port_make_sprite_menu_item <...>
 if GotParam id
  if ( %id = menu_save_game )
   if LaunchScriptDebugger has_file
    port_make_sprite_menu_item text = 'Save As New' id = menu_save_new pad_choose_script = retry_launch_save_as_new
    ; every row has its icon: the cursor looks for it
    FormatText ChecksumName = save_icon '%i_save' i = ( THEME_PREFIXES [ current_theme_prefix ] )
    make_text_sprite texture = %save_icon parent = menu_save_new
    SetScreenElementProps { id = menu_save_new event_handlers = [ { focus PlayHelperDesc params = { save_game_helper_desc use_bg } } { unfocus StopHelperDesc } ] }
   endif
  endif
 endif
endscript
script retry_launch_save_as_new
 Goto port_launch_pause_menu_save_game_sequence
endscript

script reset_career
 LaunchScriptDebugger forget
 Goto port_reset_career params = <...>
endscript

; ---- Autosave: the story, after goals, between chapters and when a level is left ----

; Never destroy a text here: its own script still runs, and the game crashes.
script port_corner_text text = 'Saving...' id = port_corner
 if ScreenElementExists id = %id
  return
 endif
 SetScreenElementLock id = root_window off
 CreateScreenElement { type = TextElement parent = root_window id = %id font = small text = %text pos = (610,418) just = [ right center ] scale = 0.9 rgba = [ 128 128 128 110 ] z_priority = 1000 }
 ; on the text itself: cutscenes stop the other scripts
 RunScriptOnScreenElement id = %id port_corner_leave
endscript
script port_corner_leave
 wait 1.5 seconds
 DoMorph alpha = 0 time = 0.3
 Die
endscript

script port_autosave_failed
 begin
  if not ScreenElementExists id = port_corner
   break
  endif
  wait 1 gameframe
 repeat 300
 wait 60 gameframes
 port_corner_text text = 'Autosave failed' id = port_corner_failed
endscript

script port_autosave_now
 if not LaunchScriptDebugger autosave_on
  return
 endif
 if inNetGame
  return
 endif
 if not GameModeEquals is_career
  return
 endif
 if levelis load_skateshop
  return
 endif
 if not CardIsInSlot
  return
 endif
 if not LaunchScriptDebugger has_file
  GetCustomSkaterName
  AppendDigitsToFilenameUntilNoClash file_type = optionsandpros filename = %display_name max_chars = 15
  EnableReset ; that script turns it off for the menus, and without it no music and no voice starts
  %quick_name = %filename
 endif
 port_corner_text
 if not GotParam at_once
  wait 3 gameframes
  LaunchScriptDebugger autosave_begin
 endif
 ; at once: the level ends now, so the command itself waits for the file
 if SaveToMemoryCard name = %quick_name type = optionsandpros
  LaunchScriptDebugger autosave_end
  if GotParam at_once
   return
  endif
  begin
   if not LaunchScriptDebugger card_busy
    break
   endif
   wait 1 gameframe
  repeat 600
  if not LaunchScriptDebugger card_failed
   return
  endif
 endif
 LaunchScriptDebugger autosave_end
 ; after "Saving...", and at once: in the next level
 KillSpawnedScript name = port_autosave_failed
 SpawnScript port_autosave_failed NotSessionSpecific = 1
endscript

script port_autosave_goal
 wait 45 gameframes
 port_autosave_now
endscript
script goal_cam_anim_post_success
 port_goal_cam_anim_post_success <...>
 LaunchScriptDebugger save_unasked
 KillSpawnedScript name = port_autosave_goal
 SpawnScript port_autosave_goal
endscript

; After the last save was loaded at the start: always the main menu, never the level of the story.
script career_autoload_launch_current_level
 memcard_menus_cleanup
 ResetAbortAndDoneScripts
 if not GetGlobalFlag flag = SOUNDS_SONGORDER_RANDOM
  PlaySongsInOrder
 else
  PlaySongsRandomly
 endif
 change show_career_startup_menu = 0
 Goto back_to_main_menu2
endscript

; "Do you want to save now?" between chapters: the answer counts, nothing is saved by itself after it.
script goal_want_to_save
 LaunchScriptDebugger save_asked
 KillSpawnedScript name = port_autosave_goal
 port_goal_want_to_save <...>
endscript

script change_level
 port_autosave_now at_once
 LaunchScriptDebugger save_unasked
 port_change_level <...>
endscript

; The options without "Camera Angle": Minus changes it while playing.
script make_theme_menu_item
 if GotParam id
  if ChecksumEquals a = %id b = menu_camera
   return
  endif
 endif
 port_make_theme_menu_item <...>
endscript

; ---- The keyboard of the console ----

script create_onscreen_keyboard text = '' keyboard_title = 'KEYBOARD' max_length = 20 min_length = 0
 port_create_onscreen_keyboard <...>
 if GotParam allowed_characters
  %plain = plain
 else
  %plain = any
 endif
 if LaunchScriptDebugger keyboard_open %plain text = %text title = %keyboard_title max_length = %max_length min_length = %min_length
  port_keyboard_show hide = hide
  KillSpawnedScript name = port_keyboard
  SpawnScript port_keyboard params = <...>
 endif
endscript
; The game's own keyboard stays behind the console's: it keeps the text, and is there if the console has none.
script port_keyboard_show
 if ScreenElementExists id = keyboard_bg_anchor
  %anchor = keyboard_bg_anchor
 else
  %anchor = keyboard_anchor
 endif
 if GotParam hide
  SetScreenElementProps id = %anchor hide
 else
  SetScreenElementProps id = %anchor unhide
 endif
endscript
script port_keyboard
 begin
  if LaunchScriptDebugger keyboard_closed
   break
  endif
  wait 1 gameframe
 repeat
 if not ScreenElementExists id = keyboard_current_string
  return
 endif
 if LaunchScriptDebugger keyboard_text
  SetScreenElementProps id = keyboard_current_string text = %typed
  Goto keyboard_done params = <...>
 endif
 if GotParam allow_cancel
  if LaunchScriptDebugger keyboard_cancelled
   Goto generic_menu_pad_back params = { callback = %keyboard_cancel_script %keyboard_cancel_params }
  endif
 endif
 if LaunchScriptDebugger keyboard_failed
  port_keyboard_show
  return
 endif
 ; a text is needed here: ask again
 wait 1 gameframe
 if ScreenElementExists id = keyboard_current_string
  Goto create_onscreen_keyboard params = <...>
 endif
endscript
