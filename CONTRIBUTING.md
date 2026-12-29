# Contributing

1. **Never commit anything of the game or made from it**: no ELF, SELF, SPRX or PRX, no `.psarc`, no translated code (`recompiled/`, `port/spu/`), no firmware,
   no pictures of the game's art, no logs. Pull requests with such files are closed.
2. Code for this game only goes into `port/`, code that any PS3 game could use into `repo/`.
3. Say how you checked a change: which track, what you saw, the fps before and after. "It compiles" is not a check.
4. After changing the launcher run `python3 tools/dev/test_launcher_ui.py`. It opens no window. Some tests need an installed game.
   A new text needs a line in `tools/lang/en.json`; the texts in the code are Russian.
5. Open an issue before a large rewrite, so that nobody does the work twice.
