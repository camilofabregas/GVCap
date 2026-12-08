# dmgbuild settings for the GVCap disk image (used by release.sh):
#   dmgbuild -s dmg/settings.py -D app=PATH/GVCap.app -D background=PATH/background.tiff -D icon=PATH/AppIcon.icns "GVCap 0.3" out.dmg
import os
app = defines["app"]
files = [app]
symlinks = {" ": "/Applications"}          # the name is a space: the folder shows without a label, as in most installers
icon = defines.get("icon")                   # volume icon (the disk on the desktop)
background = defines["background"]
format = "UDZO"
filesystem = "HFS+"
window_rect = ((200, 120), (660, 420))
default_view = "icon-view"
show_status_bar = False
show_tab_view = False
show_toolbar = False
show_pathbar = False
show_sidebar = False
icon_size = 128
text_size = 13
icon_locations = {os.path.basename(app): (170, 250), " ": (490, 250)}
