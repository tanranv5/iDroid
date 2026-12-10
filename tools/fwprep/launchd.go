// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"reflect"

	"github.com/blacktop/go-plist"
)

// Bump whenever launchdDisabledLabels, launchdDisabledAppExtensions, or
// launchdCoreKeepLabels changes so existing roots automatically re-prune from
// launchd.plist.orig on the next `fwprep data`.
const launchdPruneVersion = "p1-2-v5\n"

// Daemons disabled in /private/var/db/com.apple.xpc.launchd/disabled.plist and removed
// from /System/Library/xpc/launchd.plist. Covers hardware drivers absent on Android,
// Apple Watch/Vision companion services, always-crashing daemons, background telemetry /
// proactive / Duet schedulers, and non-essential system services (HomeKit, Siri/AI,
// cellular/telephony, iCloud/Apple ID/Store/Wallet, Find My/Health, Screen Time/MDM,
// Continuity/AirDrop, widgets/Spotlight) that no foreground iOS app depends on.
//
// Daemons whose live clients retry-loop on bootstrap_look_up or break Home Screen boot
// (bluetoothd, wifid, WirelessRadioManager, PerfPowerServices, seld, aonsensed,
// biometrickitd.pearl, mobileactivationd, manageddeviced, sleepd) are intentionally NOT here.
var launchdDisabledLabels = []string{
	// Absent SEP DRM, IOWatchdog, NVMe panic dump, CoreDevice TCP pairing.
	"com.apple.fairplayd.H2",
	"com.apple.watchdogd",
	"com.apple.DumpPanic",
	"com.apple.dt.remotepairingdeviced",

	// Apple Watch / Vision / companion sync (includes crash-looping replicatord).
	"com.apple.nanoprefsyncd.2",
	"com.apple.wcd",
	"com.apple.pairedsyncd",
	"com.apple.bulletindistributord",
	"com.apple.brook.brookcompaniond",
	"com.apple.nanophone",
	"com.apple.magicswitchd.companion",
	"com.apple.companioninferenceserviced",
	"com.apple.replicatord",
	"com.apple.nanotimekitcompaniond",
	"com.apple.watchpresenced",
	"com.apple.visioncompaniond",

	// Hardware / firmware / accessory / UWB / NFC / camera ISP updaters absent on Android.
	"com.apple.iomfb_bics_daemon",
	"com.apple.iomfb_fdr_loader",
	"com.apple.mtmergeprops",
	"com.apple.batterytrapd",
	"com.apple.peakpowermanagerd",
	"com.apple.accessoryupdaterd",
	"com.apple.driverkitd",
	"com.apple.appleh13camerad",
	"com.apple.dietappleh13camerad",
	"com.apple.uarpassetmanagerd",
	"com.apple.uarpd",
	"com.apple.uarphidd",
	"com.apple.uarppersonalizationd",
	"com.apple.usbsmartcardreaderd",
	"com.apple.retimerd",
	"com.apple.ioupsd",
	"com.apple.wifiFirmwareLoader",
	"com.apple.corerepaird",
	"com.apple.sensorkitd",
	"com.apple.SensorKitALSHelper",
	"com.apple.facemetricsd",
	"com.apple.nearbyd",
	"com.apple.wirelessinsightsd",
	"com.apple.accessoryd",
	"com.apple.caraccessoryd",
	"com.apple.dockaccessoryd",
	"com.apple.nfcd",

	// OTA / crash reporters / daemons that immediately brk on unsupported host features.
	"com.apple.OTACrashCopier",
	"com.apple.mobile.softwareupdated",
	"com.apple.DumpBasebandCrash",
	"com.apple.mobile.lockdown",
	"com.apple.terminusd",

	// Pure telemetry, analytics, and diagnostic uploaders.
	"com.apple.osanalytics.osanalyticshelper",
	"com.apple.osanalytics.osanalyticshelper.agent",
	"com.apple.analyticsagent",
	"com.apple.audioanalyticsd",
	"com.apple.ecosystemanalyticsd",
	"com.apple.geoanalyticsd",
	"com.apple.inputanalyticsd",
	"com.apple.wifianalyticsd",
	"com.apple.cloudtelemetryd",
	"com.apple.hangtelemetryd",
	"com.apple.libsqlite3.dbtelemetryd",
	"com.apple.usbctelemetryd",
	"com.apple.rtcreportingd",
	"com.apple.diagnosticspushd",
	"com.apple.logd_reporter",
	"com.apple.signpost.signpost_reporter",
	"com.apple.systemstats.microstackshot_periodic",
	"com.apple.nand.aspcarry",
	"com.apple.proactiveeventtrackerd",
	"com.apple.Maps.geocorrectiond",
	"com.apple.ap.adprivacyd",

	// Background Duet / proactive / AI / Fitness+ schedulers that trigger boot storms.
	"com.apple.biomed",
	"com.apple.contextstored",
	"com.apple.coreduetd",
	"com.apple.duetexpertd",
	"com.apple.suggestd",
	"com.apple.siriknowledged",
	"com.apple.modelcatalogd",
	"com.apple.modelmanagerd",
	"com.apple.visualintelligenced",
	"com.apple.spotlightknowledged",
	"com.apple.spotlightknowledged.updater",
	"com.apple.parsecd",
	"com.apple.triald",
	"com.apple.fitcore",
	"com.apple.fitcore.session",
	"com.apple.activityawardsd",
	"com.apple.activitysharingd",

	// HomeKit / Thread.
	"com.apple.homed",
	"com.apple.ThreadCommissionerService",

	// Siri / Speech / AI / MicroLocation / AppIntents.
	"com.apple.sirittsd",
	"com.apple.corespeechd",
	"com.apple.generativeexperiencesd",
	"com.apple.siriactionsd",
	"com.apple.ospredictiond",
	"com.apple.intelligentroutingd",
	"com.apple.milod",
	"com.apple.linkd",

	// Cellular / Telephony / FaceTime / iMessage / Voicemail.
	"com.apple.CommCenter",
	"com.apple.CommCenterMobileHelper",
	"com.apple.telephonyutilities.callservicesd",
	"com.apple.callverificationd",
	"com.apple.voicemail.vmd",
	"com.apple.identityservicesd",
	"com.apple.imagent",
	"com.apple.transparencyd",
	"com.apple.StatusKitAgent",
	"com.apple.sociallayerd",
	"com.apple.cmfsyncagent",

	// iCloud / Push / Apple ID / Store / TV / Books / GameCenter / Wallet / Finance.
	"com.apple.cloudd",
	"com.apple.apsd",
	"com.apple.syncdefaultsd",
	"com.apple.backupd",
	"com.apple.appleaccountd",
	"com.apple.appleidsetupd",
	"com.apple.akd",
	"com.apple.cdpd",
	"com.apple.ind",
	"com.apple.followupd",
	"com.apple.ndoagent",
	"com.apple.devicecheckd",
	"com.apple.adid",
	"com.apple.amsengagementd",
	"com.apple.amsaccountsd",
	"com.apple.appstored",
	"com.apple.itunesstored",
	"com.apple.bookassetd",
	"com.apple.jetpackassetd",
	"com.apple.watchlistd",
	"com.apple.videosubscriptionsd",
	"com.apple.gamed",
	"com.apple.gamepolicyd",
	"com.apple.passd",
	"com.apple.financed",
	"com.apple.seserviced",
	"com.apple.frauddefensed",

	// Location / Routine / Find My / Maps Push / Health.
	"com.apple.locationd",
	"com.apple.routined",
	"com.apple.Maps.mapspushd",
	"com.apple.findmy.findmylocated",
	"com.apple.icloud.findmydeviced",
	"com.apple.icloud.searchpartyd",
	"com.apple.healthd",

	// Screen Time / Family Controls / MDM / Device Configuration.
	"com.apple.ScreenTimeAgent",
	"com.apple.ScreenTimeSettingsAgent",
	"com.apple.UsageTrackingAgent",
	"com.apple.FamilyControlsAgent",
	"com.apple.ManagedSettingsAgent",
	"com.apple.familycircled",
	"com.apple.askpermissiond",
	"com.apple.dmd",
	"com.apple.deviceconfigurationd",
	"com.apple.DeviceConfigurationAgent",
	"com.apple.appmanagedfeaturesd",

	// Continuity / AirDrop / CarPlay / External Accessories / OTA Assets / Telemetry / Indexers.
	"com.apple.rapportd",
	"com.apple.sharingd",
	"com.apple.cloudpaird",
	"com.apple.coreservices.useractivityd",
	"com.apple.carkitd",
	"com.apple.deviceaccessd",
	"com.apple.bluetoothuserd",
	"com.apple.wifip2pd",
	"com.apple.MobileInternetSharing",
	"com.apple.mobileassetd",
	"com.apple.analyticsd",
	"com.apple.privacyaccountingd",
	"com.apple.batteryintelligenced",
	"com.apple.powerexperienced",
	"com.apple.ctkd",
	"com.apple.remoted",
	"com.apple.centaurid",
	"com.apple.networkserviceproxy",
	"com.apple.symptomsd",
	"com.apple.pfd",
	"com.apple.donotdisturbd",
	"com.apple.liveactivitiesd",
	"com.apple.mediaanalysisd",
	"com.apple.photoanalysisd",

	// Widgets / Spotlight / Accessibility / Background indexers.
	"com.apple.chronod",
	"com.apple.searchd",
	"com.apple.AccessibilityUIServer",
	"com.apple.accessibility.axassetsd",
	"com.apple.corespotlightservice",
	"com.apple.spotlight.IndexAgent",
	"com.apple.siriappintentsd",
	"com.apple.remoteappintentsd",
	"com.apple.contacts.postersyncd",
	"com.apple.contacts.donation-agent",
	"com.apple.assetsd.nebulad",
}

// Daemons an earlier prune disabled that apps turned out to need: disableDaemons takes them
// out of disabled.plist again on roots that have them there.
//   com.apple.videocodecd: VideoToolbox's decompression sessions. Without it mediaplaybackd
//   crashes at its first video (FigXPCRemoteClientCreateSecondaryConnection on the missing
//   com.apple.coremedia.videocodecd.decompressionsession.xpc) and launchd restarts it every
//   10 s, so an app playing a video through AVPlayer waits on it: Sneaky Sasquatch's two intro
//   videos kept the screen black for about 25 s.
//   com.apple.nanoregistryd, com.apple.nanoregistrylaunchd: NanoRegistry. On the first boot of
//   a Data volume profiled sets TCC overrides while SpringBoard waits for its migration, and
//   tccd asks NanoRegistry for the paired devices: with the daemon gone tccd never answers,
//   and the boot stays on the Apple logo (issue #43).
//   com.apple.dasd: the Duet activity scheduler. PosterBoard makes its poster store (and with it
//   the Home Screen's wallpaper) in a task dasd runs: without it a new Data volume has no
//   wallpaper, ever.
//   com.apple.assistantd: Siri's daemon. Without it the Spotlight app is told again and again
//   that dictation's availability changed, and asks again each time: a processor kept busy
//   for as long as iOS runs.
var launchdReenabledLabels = []string{
	"com.apple.videocodecd",
	"com.apple.nanoregistryd",
	"com.apple.nanoregistrylaunchd",
	"com.apple.dasd",
	"com.apple.assistantd",
}

// Non-default system wallpaper and StandBy (Ambient) Poster extensions removed from
// launchd.plist's AppExtensions table so PosterBoard does not spawn a burst of unused
// poster processes during boot. MercuryPosterExtension (active default wallpaper) and
// LegacyPoster/LoadingPoster/NullPoster fallbacks are preserved.
var launchdDisabledAppExtensions = []string{
	"/System/Library/ExtensionKit/Extensions/AmbientPhotoFramePosterProvider.appex",
	"/System/Library/ExtensionKit/Extensions/AvatarPosterExtension.appex",
	"/System/Library/ExtensionKit/Extensions/ClockPosterExtension.appex",
	"/System/Library/ExtensionKit/Extensions/CollectionsPoster.appex",
	"/System/Library/ExtensionKit/Extensions/DynamicBackgroundPosterExtension.appex",
	"/System/Library/ExtensionKit/Extensions/GradientBackgroundPosterExtension.appex",
	"/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex",
	"/System/Library/Frameworks/ContactsUI.framework/PlugIns/MonogramPosterExtension.appex",
	"/System/Library/PrivateFrameworks/AmbientUI.framework/PlugIns/InfographPoster.appex",
	"/System/Library/PrivateFrameworks/ClockPoster.framework/PlugIns/ClockPosterExtension.appex",
}

// Core system daemons whose launchd.plist definitions stay completely untouched (eager
// RunAtLoad/KeepAlive/LaunchEvents preserved). Includes hardware-adjacent daemons whose
// clients spin-loop or stall backboardd if disabled or deferred.
var launchdCoreKeepLabels = map[string]bool{
	"com.apple.SpringBoard":                      true,
	"com.apple.backboardd":                       true,
	"com.apple.runningboardd":                    true,
	"com.apple.logd":                             true,
	"com.apple.UserEventAgent-System":            true,
	"com.apple.containermanagerd":                true,
	"com.apple.configd":                          true,
	"com.apple.distnoted.xpc.daemon":             true,
	"com.apple.fseventsd":                        true,
	"com.apple.mobile.keybagd":                   true,
	"com.apple.mobile.usermanagerd":              true,
	"com.apple.MobileFileIntegrity":              true,
	"com.apple.powerd":                           true,
	"com.apple.powerexceptionsd":                 true,
	"com.apple.timed":                            true,
	"com.apple.syslogd":                          true,
	"com.apple.securityd":                        true,
	"com.apple.tccd":                             true,
	"com.apple.trustd":                           true,
	"com.apple.notifyd":                          true,
	"com.apple.cfprefsd.xpc.daemon.system":       true,
	"com.apple.lsd":                              true,
	"com.apple.mDNSResponder.reloaded":           true,
	"com.apple.audiomxd":                         true,
	"com.apple.iconservices.iconservicesagent":   true,
	"com.apple.pluginkit.pkd":                    true,
	"com.apple.fonts.fontservicesd":              true,
	"com.apple.filesystems.apfs_iosd":            true,
	"com.apple.ClarityBoard":                     true,
	"com.apple.checkerboard":                     true,
	"com.apple.devicerecoveryassistant":          true,
	"com.apple.dhcp6d":                           true,
	"com.apple.sntpd":                            true,
	"com.apple.bluetoothd":                       true,
	"com.apple.wifid":                            true,
	"com.apple.WirelessRadioManager":             true,
	"com.apple.PerfPowerServices":                true,
	"com.apple.seld":                             true,
	"com.apple.aonsensed":                        true,
	"dev.idroid.installd":                        true,
}

// pruneLaunchdCache rewrites /System/Library/xpc/launchd.plist (the firmware's sole job
// cache) from a preserved .orig copy: core daemons stay untouched, disabled daemons are
// removed from LaunchDaemons (so launchd never registers their MachServices or spawns them
// on demand), and all other daemons lose eager RunAtLoad/KeepAlive/LaunchEvents while
// keeping their MachServices intact so they still launch on demand.
func pruneLaunchdCache(root string) error {
	xpcDir := filepath.Join(root, "System/Library/xpc")
	cachePath := filepath.Join(xpcDir, "launchd.plist")
	origPath := cachePath + ".orig"
	stampPath := filepath.Join(xpcDir, ".launchd.pruned")

	if _, err := os.Stat(cachePath); os.IsNotExist(err) {
		return nil
	}
	if _, err := os.Stat(origPath); err == nil {
		if b, err := os.ReadFile(stampPath); err == nil && string(b) == launchdPruneVersion {
			return nil
		}
	} else if os.IsNotExist(err) {
		origBytes, err := os.ReadFile(cachePath)
		if err != nil {
			return fmt.Errorf("read launchd.plist: %w", err)
		}
		tmp := origPath + ".tmp"
		if err := os.WriteFile(tmp, origBytes, 0o644); err != nil {
			return fmt.Errorf("backup launchd.plist: %w", err)
		}
		if err := os.Rename(tmp, origPath); err != nil {
			os.Remove(tmp)
			return fmt.Errorf("commit launchd.plist.orig: %w", err)
		}
	} else {
		return err
	}

	raw, err := os.ReadFile(origPath)
	if err != nil {
		return fmt.Errorf("read launchd.plist.orig: %w", err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return fmt.Errorf("unmarshal launchd.plist: %w", err)
	}

	pruneLaunchdDoc(doc)

	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return fmt.Errorf("marshal launchd.plist: %w", err)
	}
	tmp := cachePath + ".tmp"
	if err := os.WriteFile(tmp, out, 0o644); err != nil {
		return fmt.Errorf("write launchd.plist: %w", err)
	}
	if err := os.Rename(tmp, cachePath); err != nil {
		os.Remove(tmp)
		return fmt.Errorf("replace launchd.plist: %w", err)
	}
	return os.WriteFile(stampPath, []byte(launchdPruneVersion), 0o644)
}

func pruneLaunchdDoc(doc map[string]any) {
	if lds, ok := doc["LaunchDaemons"].(map[string]any); ok {
		disabled := make(map[string]bool, len(launchdDisabledLabels))
		for _, l := range launchdDisabledLabels {
			disabled[l] = true
		}
		for key, rawJob := range lds {
			job, ok := rawJob.(map[string]any)
			if !ok {
				continue
			}
			label, _ := job["Label"].(string)
			if launchdCoreKeepLabels[label] {
				continue
			}
			if disabled[label] {
				delete(lds, key)
				continue
			}
			// Keep MachServices (and all other attributes) so user-facing daemons start on demand.
			delete(job, "RunAtLoad")
			delete(job, "KeepAlive")
			delete(job, "LaunchEvents")
		}
	}
	if appex, ok := doc["AppExtensions"].(map[string]any); ok {
		for _, key := range launchdDisabledAppExtensions {
			delete(appex, key)
		}
	}
}

// GuestFiles installs the bundled daemons in /usr/libexec before launchd starts.
const installerJobKey = "/System/Library/LaunchDaemons/dev.idroid.installd.plist"
const dnsJobKey = "/System/Library/LaunchDaemons/dev.idroid.dns.plist"
const mdnsJobKey = "/System/Library/LaunchDaemons/com.apple.mDNSResponder.plist"

func installerJob() map[string]any {
	return map[string]any{
		"Label":            "dev.idroid.installd",
		"ProgramArguments": []any{"/usr/libexec/idroid-installd"},
		"UserName":         "root",
		"RunAtLoad":        true,
		"KeepAlive":        true,
		"ProcessType":      "Background",
	}
}

// ensureOwnJobs puts iDroid's daemons into /System/Library/xpc/launchd.plist where they are
// missing or differ (`fwprep data`, and `fwprep job`, which the app runs before a boot when
// the cache lacks them: pruneLaunchdCache makes the cache again from the firmware's).
func ensureOwnJobs(root string) error {
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	raw, err := os.ReadFile(cachePath)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("read launchd.plist: %w", err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return fmt.Errorf("unmarshal launchd.plist: %w", err)
	}
	lds, ok := doc["LaunchDaemons"].(map[string]any)
	if !ok {
		return fmt.Errorf("launchd.plist has no LaunchDaemons")
	}
	want := installerJob()
	changed := !reflect.DeepEqual(lds[installerJobKey], want)
	mdns, _ := lds[mdnsJobKey].(map[string]any)
	services, _ := mdns["MachServices"].(map[string]any)
	const service = "com.apple.dnssd.service"
	_, err = os.Stat(filepath.Join(root, "usr/libexec/idroid-dns"))
	if err != nil && !os.IsNotExist(err) {
		return fmt.Errorf("stat idroid-dns: %w", err)
	}
	if err == nil && services != nil {
		job := map[string]any{
			"Label":            "dev.idroid.dns",
			"ProgramArguments": []any{"/usr/libexec/idroid-dns"},
			"UserName":         "mobile",
			"MachServices":     map[string]any{service: true},
		}
		changed = changed || services[service] != nil || !reflect.DeepEqual(lds[dnsJobKey], job)
		delete(services, service)
		lds[dnsJobKey] = job
	} else if os.IsNotExist(err) && lds[dnsJobKey] != nil && services != nil {
		delete(lds, dnsJobKey)
		services[service] = true
		changed = true
	}
	if !changed {
		return nil
	}
	lds[installerJobKey] = want
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return fmt.Errorf("marshal launchd.plist: %w", err)
	}
	tmp := cachePath + ".tmp"
	if err := os.WriteFile(tmp, out, 0o644); err != nil {
		return fmt.Errorf("write launchd.plist: %w", err)
	}
	if err := os.Rename(tmp, cachePath); err != nil {
		os.Remove(tmp)
		return fmt.Errorf("replace launchd.plist: %w", err)
	}
	return nil
}

func jobCmd(args []string) error {
	fl := flag.NewFlagSet("job", flag.ExitOnError)
	root := fl.String("root", "", "the root")
	fl.Parse(args)
	if *root == "" || fl.NArg() != 0 {
		usage()
	}
	return ensureOwnJobs(*root)
}
