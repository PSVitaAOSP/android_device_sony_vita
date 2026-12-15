#
# Packages the inherited products install that cannot work on the Vita.
# The build drops a package another product package overrides
# (LOCAL_OVERRIDES_PACKAGES); this module installs nothing itself.
#
#   Telecom, TeleService, MmsService: there is no modem or RIL (the 3G
#     modem of the PCH-1100 has no driver, ro.radio.noril). TeleService is a
#     persistent process that builds a GsmCdmaPhone at every boot, and
#     system_server binds Telecom on its main thread while the boot is still
#     running: on the DevKit that took more than the 20 s service timeout and
#     the ANR it raised made SystemUI miss its own (round 47).
#   Updater: the Vita has no recovery to apply its OTA packages.
#   Memory (README queue item 15): AudioFX is a persistent process; Calendar,
#     DeskClock, Email/Exchange2, LockClock, Profiles and WeatherProvider start at
#     boot from their BOOT_COMPLETED receivers or sync adapters; the rest are
#     apps or services the Vita has no use for (dreams, live wallpapers, printing,
#     backup, managed profiles, test shims). Every package also costs
#     system_server its parsed package and its dex in the page cache.
#     Contacts and CalendarProvider started at every boot and stayed cached (12
#     MB with the contacts provider Contacts' boot receiver queries, 6.6 MB): no
#     phone, and the calendar app is gone already.
#     PacProcessor ships its own V8 library (~7 MB on /system) solely for PAC
#     proxy autoconfig scripts, unused on this device.
#
# TelephonyProvider and BlockedNumberProvider stay: Settings' network reset
# calls into them and fails on a missing provider. ContactsProvider stays for
# the apps that read it.
#

LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := VitaRemovedPackages
LOCAL_MODULE_CLASS := APPS
LOCAL_MODULE_TAGS := optional
LOCAL_CERTIFICATE := PRESIGNED
LOCAL_PREBUILT_MODULE_FILE := /dev/null
LOCAL_UNINSTALLABLE_MODULE := true
LOCAL_OVERRIDES_PACKAGES := \
    MmsService \
    Telecom \
    TeleService \
    Updater \
    AudioFX \
    BackupRestoreConfirmation \
    BasicDreams \
    BluetoothMidiService \
    BookmarkProvider \
    BuiltInPrintService \
    Calendar \
    CalendarProvider \
    CompanionDeviceManager \
    Contacts \
    CtsShimPrebuilt \
    CtsShimPrivPrebuilt \
    DeskClock \
    Development \
    EasterEgg \
    Eleven \
    Email \
    Exchange2 \
    LineageBlackAccent \
    LineageBlackTheme \
    LineageBlueAccent \
    LineageBrownAccent \
    LineageCyanAccent \
    LineageDarkTheme \
    LineageGreenAccent \
    LineageOrangeAccent \
    LineagePinkAccent \
    LineagePurpleAccent \
    LineageRedAccent \
    LineageYellowAccent \
    LiveWallpapersPicker \
    LockClock \
    ManagedProvisioning \
    OneTimeInitializer \
    PacProcessor \
    PhotoTable \
    PicoTts \
    PrintRecommendationService \
    PrintSpooler \
    Profiles \
    SharedStorageBackup \
    Terminal \
    VitaScoTest \
    WallpaperBackup \
    WeatherProvider
include $(BUILD_PREBUILT)

#
# Daemons the inherited products install that the Vita does not use (base.mk,
# embedded.mk): perfprofd (a profile collector for Google's servers, a resident
# late_start service), the CAS HAL (conditional access for broadcast TV), racoon and
# mtpd (legacy IPsec/L2TP/PPTP VPN; VpnService apps use tun), storaged (eMMC wear
# statistics), thermalserviced (thermal events from a thermal HAL the Vita has none of).
# LOCAL_OVERRIDES_MODULES drops them and their init scripts (build/make/core/main.mk).
#
include $(CLEAR_VARS)
LOCAL_MODULE := VitaRemovedExecutables
LOCAL_MODULE_CLASS := EXECUTABLES
LOCAL_MODULE_TAGS := optional
LOCAL_PREBUILT_MODULE_FILE := /dev/null
LOCAL_UNINSTALLABLE_MODULE := true
LOCAL_OVERRIDES_MODULES := \
    perfprofd \
    vndservicemanager \
    android.hardware.configstore@1.0-service \
    cameraserver \
    android.hardware.camera.provider@2.4-service \
    drmserver \
    mediadrmserver \
    android.hardware.drm@1.0-service \
    android.hardware.cas@1.0-service \
    android.hardware.gatekeeper@1.0-service \
    racoon \
    mtpd \
    storaged \
    thermalserviced
include $(BUILD_PREBUILT)
