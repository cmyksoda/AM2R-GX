#include "gx_renderer.h"
#include "input.h"
#include "log.h"
#include "loop.h"
#include "hooks.h"
#include "overscan.h"
#include "patcher.h"
#include "wii_log.h"
#include "wii_mem.h"
#include "wii_paths.h"
#include "wii_video.h"

#include <ctype.h>
#include <gccore.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AM2R_GX_VERSION "1.3.3" /* keep in step with wii/hbc/meta.xml */

static void wait_home(const char *why, bool haveLog)
{
	logError("%s\nHold HOME to quit.\n", why);
	WiiVideo_panic("could not start", why, haveLog);
	while (SYS_MainLoop()) {
		if (WiiInput_shouldQuit())
			break;
		VIDEO_WaitVSync();
	}
}

/* GameMaker saves under the game's name (GEN8), so a mod that renames its game keeps its saves apart from AM2R's, as on a
 * PC; Randovania's AM2R_RDV deletes the saves it can't read. */
static void pick_save_folder(char *dir, size_t size)
{
	u8 head[60], raw[4];
	char name[33] = "";
	u32 at, len, i;
	FILE *f = fopen(WII_DATA_WIN, "rb");

	if (f && fread(head, 1, sizeof head, f) == sizeof head && memcmp(head, "FORM", 4) == 0 &&
	    memcmp(head + 8, "GEN8", 4) == 0) {
		at = head[56] | head[57] << 8 | head[58] << 16 | (u32)head[59] << 24;
		if (at >= 4 && fseek(f, (long)at - 4, SEEK_SET) == 0 && fread(raw, 1, 4, f) == 4) {
			len = raw[0] | raw[1] << 8 | raw[2] << 16 | (u32)raw[3] << 24;
			if (len > 0 && len < sizeof name && fread(name, 1, len, f) == len)
				name[len] = '\0';
		}
	}
	if (f)
		fclose(f);
	for (i = 0; name[i]; i++)
		if (!isalnum((unsigned char)name[i]) && name[i] != '_' && name[i] != '-')
			name[i] = '_';
	if (!name[0] || strcmp(name, "AM2R") == 0) {
		snprintf(dir, size, "%s/save", WII_APP_DIR);
		return;
	}
	snprintf(dir, size, "%s/mod_saves", WII_APP_DIR);
	mkdir(dir, 0777);
	snprintf(dir, size, "%s/mod_saves/%s", WII_APP_DIR, name);
	mkdir(dir, 0777);
	logInfo("saves for \"%s\" go in %s\n", name, dir);
}

static void log_mallinfo(const char *when)
{
	struct mallinfo mi = mallinfo();

	logInfo("mallinfo %s: arena=%d ordblks=%d uordblks=%d fordblks=%d keepcost=%d\n",
	        when, mi.arena, mi.ordblks, mi.uordblks, mi.fordblks, mi.keepcost);
	/* Once sbrk crosses into MEM2, mallinfo counts the ~240 MB address hole as in-use.
	 * The arenas are the trustworthy figure. */
	logInfo("arena %s: mem1_free=%u mem2_free=%u\n",
	        when, (unsigned)SYS_GetArena1Size(), (unsigned)SYS_GetArena2Size());
}

int main(int argc, char **argv)
{
	static char saveDir[80], logPath[80], prevLogPath[96], why[300];
	CommandLineArgs args;
	const char *tape;
	int rc;

	WiiMem_init();
	WiiInput_init();
	if (!WiiVideo_init()) {
		wait_home("the video could not start", false);
		return 1;
	}

	if (!WiiPaths_init(argc, argv)) {
		wait_home("No SD card or USB drive found. Put the one with the apps/am2r folder into the Wii, then start AM2R GX again.", false);
		return 1;
	}
	snprintf(saveDir, sizeof saveDir, "%s/save", WII_APP_DIR);
	snprintf(logPath, sizeof logPath, "%s/profile.txt", WII_APP_DIR);
	snprintf(prevLogPath, sizeof prevLogPath, "%s/profile-previous.txt", WII_APP_DIR);

	mkdir(WII_APP_DIR, 0777);
	mkdir(WII_GAME_DIR, 0777);
	mkdir(saveDir, 0777);

	if (chdir(WII_APP_DIR) != 0)
		logWarn("chdir(%s) failed — paths stay absolute\n", WII_APP_DIR);

	/* A tester restarts after a freeze; the log of the boot that froze must survive that. */
	unlink(prevLogPath);
	rename(logPath, prevLogPath);
	if (!WiiLog_open(logPath))
		logWarn("could not open %s — console only\n", logPath);
	Wii_hooksBoot(argc, argv);

	Overscan_load();
	WiiVideo_setActiveWidth(Overscan_viWidth());

	logInfo("AM2R GX " AM2R_GX_VERSION " from %s\n", WII_APP_DIR);
	logInfo("mode %ux%u xfb=%u aspect=%s\n", WiiVideo_fbWidth(), WiiVideo_efbHeight(),
		WiiVideo_rmode() ? WiiVideo_rmode()->xfbHeight : 0,
		WiiVideo_isWide() ? "16:9 stretch" : "4:3 fill");
	log_mallinfo("boot");

	WiiPatcher_run();
	WiiVideo_leaveConsole();
	WiiLog_sync();
	if (access(WII_DATA_WIN, R_OK) != 0) {
		snprintf(why, sizeof why,
			 "No game data yet. Put your AM2R_11.zip (the AM2R 1.1 download) into %s/, next to the "
			 "patch folder, and start AM2R GX again: the first boot builds AM2R 1.5.5 from it.",
			 WII_APP_DIR);
		wait_home(WiiPatcher_error() ? WiiPatcher_error() : why, true);
		WiiLog_close();
		return 1;
	}

	memset(&args, 0, sizeof(args));
	args.exitAtFrame = -1; // run until the player holds HOME
	args.speedMultiplier = 1.0;
	args.osType = OS_WINDOWS;
	args.windowWidth = WII_FB_W;
	args.windowHeight = WII_FB_H;
#ifdef ENABLE_VM_GML_PROFILER
	args.profilerFramesBetween = 200; // periodic ms/frame; enough for perf without per-frame SD spam
#endif
	args.loadType = DATAWINLOADTYPE_LOAD_PER_CHUNK;
	args.lazyRooms = true;
	args.lazyTextures = true;
	args.lazyAudio = true;
	args.renderer = NOOP;
	args.dataWinPath = WII_DATA_WIN;
	pick_save_folder(saveDir, sizeof saveDir);
	args.saveFolder = saveDir;

	if ((tape = Wii_hooksTape())) {
		args.playbackInputsPath = tape;
		/* 1.5.5 calls randomize() at boot; a tape only replays if that stays a no-op. */
		args.hasSeed = true;
		logInfo("replaying %s\n", tape);
	}
	Wii_hooksBeforeLoop();

	rc = loop(args, argc > 0 && argv && argv[0] ? argv[0] : "boot.dol");
	WiiVideo_settle();
	WiiInput_shutdown();
	if (GxRenderer_fatal())
		wait_home(GxRenderer_fatal(), true);
	log_mallinfo("exit");
	logInfo("loop returned %d\n", rc);
	freeCommandLineArgs(&args);
	WiiLog_close();
	Wii_hooksExit(); /* after the close: the log file must be complete */
	return rc;
}
