#pragma once

#define IDI_APP         101

#define IDC_STARTSTOP   1020
#define IDC_MIXER       1021
#define IDC_STATUS      1022
#define IDC_DEFAULT     1023
#define IDC_COUNT       1024
#define IDC_EVENTS      1025
#define IDC_AUTOSTART   1026
#define IDC_CAPTION     1040    // static "Outputs" / "Volume" / "Delay" captions

// Per-output controls: IDC_SLOT + output * 10 + part
#define IDC_SLOT        1100
#define IDC_PART_LABEL  0
#define IDC_PART_COMBO  1
#define IDC_PART_VOL    2
#define IDC_PART_VOLTXT 3
#define IDC_PART_DELAY  4
#define IDC_PART_DLYTXT 5

#define IDM_ENABLE      2001
#define IDM_CONFIG      2002
#define IDM_AUTOSTART   2003
#define IDM_EXIT        2004
