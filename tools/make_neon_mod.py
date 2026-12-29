#!/usr/bin/env python3
"""The mod "Neon Colour": a line of its own in the garage for the colour of the neon wheels. It changes one file of the
game, the garage's menu, and mods.py puts its changes together with those of other mods; the colour itself is put on
the wheels by the port (port/neon.cpp).

    make_neon_mod.py [OUT.zip]"""
import os, re, sys, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mods, profile_mod

MENU = "/ui/fe/customise_menu.xml"
HERE = "FE/Screens/NeonScreen/items/"
ON = "FE/Screens/CustomisationMainMenu/items/neon_on/offsety &gt; 0.5"      # the port tells the menu numbers by moving things nobody sees
COLOURS = ((14, "КРАСНЫЙ"), (42, "ОРАНЖЕВЫЙ"), (68, "ЖЁЛТЫЙ"), (90, "САЛАТОВЫЙ"), (150, "ЗЕЛЁНЫЙ"), (178, "БИРЮЗОВЫЙ"), (205, "ГОЛУБОЙ"), (255, "СИНИЙ"), (290, "ФИОЛЕТОВЫЙ"), (322, "ПУРПУРНЫЙ"), (346, "РОЗОВЫЙ"))


LINES = ON.partition(' ')[0].replace('offsety', 'offsetx')       # the port writes there how many lines the menu has


def colour_name():
    out = "'КРАСНЫЙ'"
    for top, name in reversed(COLOURS): out = "IfString(%sneon_hue/value_float&lt;%d, '%s', %s)" % (HERE, round(top / 3.6), name, out)
    return "$IfString(%sneon_sat/value_float&lt;12, 'БЕЛЫЙ', %s)" % (HERE, out)


def mark(name): return '<Slider name="%s" macro="ms3CusNoShow" focus="false" offsetx="0px" offsety="0px" width="1px" height="1px" minvalue="0" maxvalue="1" minstep="1" maxstep="1" />' % name


def row(n, name, title, top, step, big, text):
    y = 60 + 84 * n; first = '' if n else ' focus="true"'
    return f'''
				<Panel name="p_{name}" offsetx="40px" offsety="{y}px" width="280px" height="80px" visibility_animation="FadeIn">
					<Image width="1.0" height=".9" offsetx="0.0" offsety="0.0" src="paint_box.dds" autosize="false" />
					<Text macro="ms3CusBox" offsetx="20px" offsety="10px" leftbutton="none" rightbutton="none" string="{title}" />
					<Text macro="ms3CusBox(Right)" offsetx="-60px" offsety="10px" string="{text}" />
					<Slider name="{name}"{first} macro="ms3Cus" offsetx="58px" offsety="45px" width="160px" height="18px" minvalue="0" maxvalue="{top}" minstep="{step}" maxstep="{big}" />
				</Panel>
				<Panel name="light{n}" offsetx="30px" offsety="{y - 3}px" width="280px" height="40px">
					<Image name="chev_left" width="20px" height="34px" offsetx="10px" offsety="5px" src="chevron_l.dds" autosize="false" />
					<Image name="chev_right" width="20px" height="34px" offsetx="270px" offsety="5px" src="chevron_r.dds" autosize="false" />
					<Image name="chev_mid" width="252px" height="34px" offsetx="24px" offsety="5px" src="yellow_selection.dds" autosize="false" />
				</Panel>'''


# the first row: the colour's name in place of a title, and its place on the circle of colours in percent (the picture has a % in it)
ROWS = (("neon_hue", colour_name(), 100, 1, 3, "$ToString(%sneon_hue/value_int)" % HERE), ("neon_sat", "СОЧНОСТЬ", 100, 5, 10, "$ToString(%sneon_sat/value_int)" % HERE), ("neon_val", "ЯРКОСТЬ", 100, 5, 10, "$ToString(%sneon_val/value_int)" % HERE))


def screen():
    lights = "".join('''
			<Case focus_item="%s">%s
			</Case>''' % (r[0], "".join('\n\t\t\t\t<DataBinding databinding="%slight%d/visible" value="%s" />' % (HERE, k, "true" if k == n else "false") for k in range(3))) for n, r in enumerate(ROWS))
    return '''		<!-- NEON COLOUR (mod) -->
		<Screen name="NeonScreen">
			<Panel macro="ms3CusHolder" name="toppanel" offsety="100px" height="320px" width="300px" offsetx="110px" visibility_animation="FadeIn">
			</Panel>

			<Panel name="holder" offsetx="80px" offsety="108px">''' + "".join(row(n, *r) for n, r in enumerate(ROWS)) + '''

				<Panel name="funkyHeader02" macro="CusFunkPanel" visibility_animation="FadeIn">
					<Image src="black_splat01.dds" x="-80px" y="50px" css_style="Textured" rotation="359" />
					<Image src="paint_icon.dds" x="86px" y="104px" css_style="Textured" rotation="352.0" yscale="0.7" xscale="0.7" />
					<Image src="header_medium.dds" x="-20px" y="110px" css_style="Textured" yscale="0.8" rotation="359.5" />
					<Text name="ManinMenuTitle" macro="header3" string="ЦВЕТ НЕОНА" />
				</Panel>
			</Panel>

			<ButtonPrompt macro="BottomRight" css_style="GrungeCrap">
				<Prompt icon="BUTTON_triangle.dds" id="Generic::ResetDefaultsUpper" />
				<Prompt icon="cancel" id="Generic::BACK" />
			</ButtonPrompt>
''' + lights + '''

			<Case button="triangle">''' + '\n\t\t\t\t<DataBinding databinding="%sneon_hue/offsety" value="1" />' % HERE + '''
			</Case>
			<Flow macro="back" />
		</Screen>

'''


def change(xml):
    t = xml.decode("utf-8-sig"); crlf = "\r\n" in t; t = t.replace("\r\n", "\n")
    def put(after, text, before=False):
        nonlocal t
        if t.count(after) != 1: raise ValueError("this garage menu is a different one: %r" % after[:60])
        t = t.replace(after, text + after if before else after + text)
    put('<Entry lams="VehicleCustomisation::PersonalisationCaps" value="Extras" />\n', '\t\t\t\t\t<Entry string="ЦВЕТ НЕОНА" value="Neon" visible="$' + ON + '" />\n')
    put('<Flow focus_item="TopMenu" button="accept" focus_item_value="Extras" target="ExtrasScreen" />\n', '\t\t\t<Flow focus_item="TopMenu" button="accept" focus_item_value="Neon" target="NeonScreen" />\n')
    put('lams="VehicleCustomisation::CustomisationCaps" />\n\t\t\t\t</Panel>\n', '\t\t\t\t' + mark("neon_on") + '\n')
    frame = '<Panel macro="ms3CusHolder" name="toppanel" offsety="116px" height="%s" width="300px" offsetx="110px" visibility_animation="FadeIn">\n'
    if t.count(frame % "430px") != 1: raise ValueError("the frame of the garage menu is a different one")
    t = t.replace(frame % "430px", frame % ("$(0.0013889*IfInt(%s,71+41*%s,430))" % (LINES + " &gt; 5", LINES)))
    put('\t\t<!-- RACE NUMBER -->\n', screen(), True)
    return b"\xef\xbb\xbf" + (t.replace("\n", "\r\n") if crlf else t).encode()


ABOUT = """Neon Colour — цвет неоновых дисков для MotorStorm Apocalypse

Когда на машине стоят неоновые диски, в гараже появляется пункт «ЦВЕТ НЕОНА»:
три ползунка (оттенок, сочность, яркость), цвет виден сразу на машине.
Треугольник возвращает заводской цвет.

Мод рассчитан на порт для Linux: сам цвет на диски ставит порт.
На PS3 и в RPCS3 пункт меню не появится.
Порядок в списке модов не важен: меню объединяется с другими модами.
"""


def main(out=None):
    out = out or os.path.join(mods.FOLDER, "Neon Colour.zip")
    with zipfile.ZipFile(out + ".new", "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("README.txt", ABOUT)
        z.writestr(MENU[1:], change(profile_mod.newest(MENU, mods.Psarc(mods.BASE))[1]))
    os.replace(out + ".new", out); print(out)


if __name__ == "__main__": main(*sys.argv[1:])
