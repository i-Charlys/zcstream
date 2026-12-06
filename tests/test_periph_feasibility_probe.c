#ifdef _WIN32
#define COBJMACROS
#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dxgi1_6.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#endif

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
DEFINE_GUID(ZC_PRB_IID_IDXGIFactory1, 0x770aae78, 0xf26f, 0x4dba, 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87);
DEFINE_GUID(ZC_PRB_IID_IDXGIOutput6, 0x068346e8, 0xaaec, 0x4b84, 0xad, 0xd7, 0x13, 0x7f, 0x51, 0x3f, 0x77, 0xa1);
DEFINE_GUID(ZC_PRB_MFT_CATEGORY_VIDEO_ENCODER, 0xf79eac7d, 0xe545, 0x4387, 0xbd, 0xee, 0xd6, 0x47, 0xd7, 0xbd, 0xe4, 0x2a);
DEFINE_GUID(ZC_PRB_MFT_CATEGORY_VIDEO_DECODER, 0xd6c02d4b, 0x6833, 0x45b4, 0x97, 0x1a, 0x05, 0xa4, 0xb0, 0x4b, 0xab, 0x91);
DEFINE_GUID(ZC_PRB_MFMediaType_Video, 0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(ZC_PRB_MFVideoFormat_H264, 0x34363248, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(ZC_PRB_MFVideoFormat_HEVC, 0x43564548, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(ZC_PRB_MFVideoFormat_AV1,  0x31305641, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(ZC_PRB_MFT_FRIENDLY_NAME_Attribute, 0x314ffbae, 0x5b41, 0x4c95, 0x9c, 0x19, 0x4e, 0x7d, 0x58, 0x6f, 0xac, 0xe3);

#ifndef KEYEVENTF_UNICODE
#define KEYEVENTF_UNICODE 0x0004U
#endif
#ifndef VK_PACKET
#define VK_PACKET 0xE7U
#endif
#endif

/* =========================================================================
 * Probe 1: Unicode / IME Translation Feasibility (Pure Logic/Query, NO SendInput)
 * ========================================================================= */

static size_t utf32_to_utf16(uint32_t cp, uint16_t out[2]) {
  if (cp <= 0xFFFFU) {
    if (cp >= 0xD800U && cp <= 0xDFFFU) return 0U;
    out[0] = (uint16_t)cp;
    return 1U;
  }
  if (cp <= 0x10FFFFU) {
    uint32_t v = cp - 0x10000U;
    out[0] = (uint16_t)(0xD800U + (v >> 10));
    out[1] = (uint16_t)(0xDC00U + (v & 0x3FFU));
    return 2U;
  }
  return 0U;
}

static uint32_t utf16_to_utf32(const uint16_t in[2], size_t n) {
  if (n == 1U) return (uint32_t)in[0];
  if (n == 2U && in[0] >= 0xD800U && in[0] <= 0xDBFFU &&
      in[1] >= 0xDC00U && in[1] <= 0xDFFFU) {
    return 0x10000U + (((uint32_t)(in[0] - 0xD800U) << 10) |
                       (uint32_t)(in[1] - 0xDC00U));
  }
  return 0U;
}

static void probe_unicode_ime(void) {
  static const uint32_t samples[5] = {
    0x0041U,  /* 'A' */
    0x00E9U,  /* 'é' */
    0x20ACU,  /* '€' */
    0x4E2DU,  /* '中' */
    0x1F680U  /* '🚀' (surrogate pair) */
  };
  for (size_t i = 0U; i < 5U; ++i) {
    uint16_t u16[2] = {0, 0};
    size_t n = utf32_to_utf16(samples[i], u16);
    assert(n == (samples[i] > 0xFFFFU ? 2U : 1U));
    assert(utf16_to_utf32(u16, n) == samples[i]);
#ifdef _WIN32
    /* Verify INPUT struct encoding with KEYEVENTF_UNICODE (never sent!) */
    INPUT syn[2];
    memset(syn, 0, sizeof(syn));
    for (size_t k = 0U; k < n; ++k) {
      syn[k].type = INPUT_KEYBOARD;
      syn[k].ki.wVk = 0;
      syn[k].ki.wScan = u16[k];
      syn[k].ki.dwFlags = KEYEVENTF_UNICODE;
    }
    assert(syn[0].ki.wScan == u16[0]);
#endif
  }

#ifdef _WIN32
  HKL hkl = GetKeyboardLayout(0);
  SHORT vk_a = VkKeyScanExA('a', hkl);
  SHORT vk_at = VkKeyScanExA('@', hkl);
  UINT sc_a = (vk_a != -1) ? MapVirtualKeyExA((UINT)(vk_a & 0xFF), MAPVK_VK_TO_VSC, hkl) : 0U;
  UINT sc_slash = 0U;
  SHORT vk_slash = VkKeyScanExA('/', hkl);
  if (vk_slash != -1) {
    sc_slash = MapVirtualKeyExA((UINT)(vk_slash & 0xFF), MAPVK_VK_TO_VSC, hkl);
  }
  printf("[PROBE] unicode_ime: status=READY utf32_surrogate_roundtrip=5/5 vk_packet=0x%02X "
         "hkl=0x%p a_sc=0x%02X at_vk=0x%04X slash_sc=0x%02X (zero SendInput emitted)\n",
         (unsigned)VK_PACKET, (void *)hkl, (unsigned)sc_a,
         (unsigned)(vk_at & 0xFFFF), (unsigned)sc_slash);
#else
  printf("[PROBE] unicode_ime: status=READY utf32_surrogate_roundtrip=5/5 (non-Win32 logic check)\n");
#endif
}

/* =========================================================================
 * Probe 2: Virtual Display / Headless IDD Probe
 * ========================================================================= */

#ifdef _WIN32
static bool is_virtual_display_name(const char *s) {
  if (!s) return false;
  const char *keys[7] = {"Parsec", "Virtual", "IddCx", "Indirect", "VDD", "Sunshine", "Meta"};
  for (size_t i = 0U; i < 7U; ++i) {
    const char *p = s;
    size_t klen = strlen(keys[i]);
    while (*p) {
      bool match = true;
      for (size_t j = 0U; j < klen; ++j) {
        char a = p[j];
        char b = keys[i][j];
        if (!a) { match = false; break; }
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) { match = false; break; }
      }
      if (match) return true;
      p++;
    }
  }
  return false;
}
#endif

static void probe_virtual_display(void) {
#ifdef _WIN32
  int total_dev = 0;
  int attached_dev = 0;
  int virtual_dev = 0;
  DISPLAY_DEVICEA dd;
  memset(&dd, 0, sizeof(dd));
  dd.cb = sizeof(dd);
  for (DWORD idx = 0; EnumDisplayDevicesA(NULL, idx, &dd, 0); ++idx) {
    total_dev++;
    bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0U;
    bool is_virt = is_virtual_display_name(dd.DeviceString);
    if (attached) attached_dev++;
    if (is_virt) virtual_dev++;
    DEVMODEA dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (attached && EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
      printf("[PROBE] virtual_display_item: dev=%s adapter=\"%s\" mode=%lux%lu@%luHz attached=1 virtual=%d\n",
             dd.DeviceName, dd.DeviceString,
             (unsigned long)dm.dmPelsWidth, (unsigned long)dm.dmPelsHeight,
             (unsigned long)dm.dmDisplayFrequency, is_virt ? 1 : 0);
    } else if (is_virt) {
      printf("[PROBE] virtual_display_item: dev=%s adapter=\"%s\" attached=0 virtual=1\n",
             dd.DeviceName, dd.DeviceString);
    }
    memset(&dd, 0, sizeof(dd));
    dd.cb = sizeof(dd);
  }

  int dxgi_outputs = 0;
  IDXGIFactory1 *fac = NULL;
  if (SUCCEEDED(CreateDXGIFactory1(&ZC_PRB_IID_IDXGIFactory1, (void **)&fac)) && fac) {
    IDXGIAdapter1 *ad = NULL;
    for (UINT ai = 0; IDXGIFactory1_EnumAdapters1(fac, ai, &ad) != DXGI_ERROR_NOT_FOUND; ++ai) {
      IDXGIOutput *out = NULL;
      for (UINT oi = 0; IDXGIAdapter1_EnumOutputs(ad, oi, &out) != DXGI_ERROR_NOT_FOUND; ++oi) {
        DXGI_OUTPUT_DESC od;
        memset(&od, 0, sizeof(od));
        if (SUCCEEDED(IDXGIOutput_GetDesc(out, &od))) {
          dxgi_outputs++;
        }
        IDXGIOutput_Release(out);
      }
      IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(fac);
  }
  printf("[PROBE] virtual_display: enum_devices=%d attached=%d dxgi_outputs=%d idd_virtual_detected=%d\n",
         total_dev, attached_dev, dxgi_outputs, virtual_dev);
#else
  printf("[PROBE] virtual_display: skipped (non-Win32)\n");
#endif
}

/* =========================================================================
 * Probe 3: ViGEmBus & XInput Slot Probe
 * ========================================================================= */

#ifdef _WIN32
typedef struct {
  WORD wButtons;
  BYTE bLeftTrigger;
  BYTE bRightTrigger;
  SHORT sThumbLX;
  SHORT sThumbLY;
  SHORT sThumbRX;
  SHORT sThumbRY;
} zc_prb_xinput_gamepad_t;

typedef struct {
  DWORD dwPacketNumber;
  zc_prb_xinput_gamepad_t Gamepad;
} zc_prb_xinput_state_t;

typedef DWORD(WINAPI *pfn_prb_xinput_get_state_t)(DWORD, zc_prb_xinput_state_t *);
typedef void *(WINAPI *pfn_prb_vigem_alloc_t)(void);
typedef uint32_t(WINAPI *pfn_prb_vigem_connect_t)(void *);
typedef void(WINAPI *pfn_prb_vigem_disconnect_t)(void *);
typedef void(WINAPI *pfn_prb_vigem_free_t)(void *);
typedef void *(WINAPI *pfn_prb_vigem_target_alloc_t)(void);
typedef void(WINAPI *pfn_prb_vigem_target_free_t)(void *);
#endif

static void probe_vigem_xinput(void) {
#ifdef _WIN32
  bool vigem_dll = false;
  bool vigem_bus_connected = false;
  bool vigem_has_ds4 = false;
  uint32_t vigem_rc = 0U;

  HMODULE h_vigem = LoadLibraryA("ViGEmClient.dll");
  if (h_vigem) {
    vigem_dll = true;
    pfn_prb_vigem_alloc_t p_alloc = (pfn_prb_vigem_alloc_t)(void *)GetProcAddress(h_vigem, "vigem_alloc");
    pfn_prb_vigem_connect_t p_conn = (pfn_prb_vigem_connect_t)(void *)GetProcAddress(h_vigem, "vigem_connect");
    pfn_prb_vigem_disconnect_t p_disc = (pfn_prb_vigem_disconnect_t)(void *)GetProcAddress(h_vigem, "vigem_disconnect");
    pfn_prb_vigem_free_t p_free = (pfn_prb_vigem_free_t)(void *)GetProcAddress(h_vigem, "vigem_free");
    pfn_prb_vigem_target_alloc_t p_ds4 = (pfn_prb_vigem_target_alloc_t)(void *)GetProcAddress(h_vigem, "vigem_target_ds4_alloc");
    vigem_has_ds4 = (p_ds4 != NULL);
    if (p_alloc && p_conn && p_disc && p_free) {
      void *client = p_alloc();
      if (client) {
        vigem_rc = p_conn(client);
        vigem_bus_connected = (vigem_rc == 0x20000000U); /* VIGEM_ERROR_NONE */
        if (vigem_bus_connected) {
          p_disc(client);
        }
        p_free(client);
      }
    }
    FreeLibrary(h_vigem);
  }

  int xinput_connected = 0;
  const char *xinput_dll_name = "none";
  HMODULE h_xi = LoadLibraryA("xinput1_4.dll");
  if (h_xi) xinput_dll_name = "xinput1_4.dll";
  if (!h_xi) { h_xi = LoadLibraryA("xinput1_3.dll"); if (h_xi) xinput_dll_name = "xinput1_3.dll"; }
  if (!h_xi) { h_xi = LoadLibraryA("xinput9_1_0.dll"); if (h_xi) xinput_dll_name = "xinput9_1_0.dll"; }
  if (h_xi) {
    pfn_prb_xinput_get_state_t p_get = (pfn_prb_xinput_get_state_t)(void *)GetProcAddress(h_xi, "XInputGetState");
    if (p_get) {
      for (DWORD slot = 0; slot < 4; ++slot) {
        zc_prb_xinput_state_t st;
        memset(&st, 0, sizeof(st));
        if (p_get(slot, &st) == ERROR_SUCCESS) {
          xinput_connected++;
        }
      }
    }
    FreeLibrary(h_xi);
  }

  printf("[PROBE] vigem_xinput: vigem_dll=%d vigem_bus_connected=%d vigem_rc=0x%08lX vigem_ds4_api=%d "
         "xinput_dll=%s xinput_slots_connected=%d/4\n",
         vigem_dll ? 1 : 0, vigem_bus_connected ? 1 : 0, (unsigned long)vigem_rc,
         vigem_has_ds4 ? 1 : 0, xinput_dll_name, xinput_connected);
#else
  printf("[PROBE] vigem_xinput: skipped (non-Win32)\n");
#endif
}

/* =========================================================================
 * Probe 4: Hardware Video Codec (MFTEnumEx) & HDR (DXGI_OUTPUT_DESC1)
 * ========================================================================= */

#ifdef _WIN32
static UINT32 probe_mf_codec_list(const GUID *category, const GUID *subtype,
                                  bool is_enc, const char *label) {
  MFT_REGISTER_TYPE_INFO type_info;
  memset(&type_info, 0, sizeof(type_info));
  type_info.guidMajorType = ZC_PRB_MFMediaType_Video;
  type_info.guidSubtype = *subtype;

  IMFActivate **acts = NULL;
  UINT32 count = 0U;
  UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
  HRESULT hr = MFTEnumEx(*category, flags,
                         is_enc ? NULL : &type_info,
                         is_enc ? &type_info : NULL,
                         &acts, &count);
  if (FAILED(hr) || !acts) {
    printf("[PROBE] hw_codec_%s: count=0 hr=0x%08lx\n", label, (unsigned long)hr);
    return 0U;
  }
  for (UINT32 i = 0U; i < count; ++i) {
    WCHAR *wname = NULL;
    UINT32 wlen = 0U;
    char name[128];
    snprintf(name, sizeof(name), "<unknown>");
    if (SUCCEEDED(IMFActivate_GetAllocatedString(acts[i], &ZC_PRB_MFT_FRIENDLY_NAME_Attribute, &wname, &wlen)) && wname) {
      WideCharToMultiByte(CP_UTF8, 0, wname, -1, name, sizeof(name), NULL, NULL);
      CoTaskMemFree(wname);
    }
    printf("[PROBE] hw_codec_%s[%u]: \"%s\"\n", label, (unsigned)i, name);
    IMFActivate_Release(acts[i]);
  }
  CoTaskMemFree(acts);
  return count;
}

static bool probe_dll_present(const char *dll_name) {
  HMODULE h = LoadLibraryA(dll_name);
  if (h) {
    FreeLibrary(h);
    return true;
  }
  return false;
}
#endif

static void probe_hw_codecs_and_hdr(void) {
#ifdef _WIN32
  HRESULT hr_co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  HRESULT hr_mf = MFStartup(MF_VERSION, MFSTARTUP_LITE);

  UINT32 h264_enc = 0, hevc_enc = 0, av1_enc = 0;
  UINT32 h264_dec = 0, hevc_dec = 0, av1_dec = 0;
  if (SUCCEEDED(hr_mf)) {
    h264_enc = probe_mf_codec_list(&ZC_PRB_MFT_CATEGORY_VIDEO_ENCODER, &ZC_PRB_MFVideoFormat_H264, true, "h264_enc");
    hevc_enc = probe_mf_codec_list(&ZC_PRB_MFT_CATEGORY_VIDEO_ENCODER, &ZC_PRB_MFVideoFormat_HEVC, true, "hevc_enc");
    av1_enc  = probe_mf_codec_list(&ZC_PRB_MFT_CATEGORY_VIDEO_ENCODER, &ZC_PRB_MFVideoFormat_AV1,  true, "av1_enc");
    h264_dec = probe_mf_codec_list(&ZC_PRB_MFT_CATEGORY_VIDEO_DECODER, &ZC_PRB_MFVideoFormat_H264, false, "h264_dec");
    hevc_dec = probe_mf_codec_list(&ZC_PRB_MFT_CATEGORY_VIDEO_DECODER, &ZC_PRB_MFVideoFormat_HEVC, false, "hevc_dec");
    av1_dec  = probe_mf_codec_list(&ZC_PRB_MFT_CATEGORY_VIDEO_DECODER, &ZC_PRB_MFVideoFormat_AV1,  false, "av1_dec");
    MFShutdown();
  }

  bool nvenc_dll = probe_dll_present("nvEncodeAPI64.dll");
  bool amf_dll   = probe_dll_present("amfrt64.dll");
  bool qsv_dll   = probe_dll_present("libmfxhw64.dll") || probe_dll_present("onevpl.dll");

  printf("[PROBE] hw_codecs: h264_enc=%u hevc_enc=%u av1_enc=%u h264_dec=%u hevc_dec=%u av1_dec=%u "
         "nvenc_dll=%d amf_dll=%d qsv_dll=%d\n",
         (unsigned)h264_enc, (unsigned)hevc_enc, (unsigned)av1_enc,
         (unsigned)h264_dec, (unsigned)hevc_dec, (unsigned)av1_dec,
         nvenc_dll ? 1 : 0, amf_dll ? 1 : 0, qsv_dll ? 1 : 0);

  IDXGIFactory1 *fac = NULL;
  int hdr_outputs = 0;
  int total_outputs = 0;
  if (SUCCEEDED(CreateDXGIFactory1(&ZC_PRB_IID_IDXGIFactory1, (void **)&fac)) && fac) {
    IDXGIAdapter1 *ad = NULL;
    for (UINT ai = 0; IDXGIFactory1_EnumAdapters1(fac, ai, &ad) != DXGI_ERROR_NOT_FOUND; ++ai) {
      DXGI_ADAPTER_DESC1 adesc;
      IDXGIAdapter1_GetDesc1(ad, &adesc);
      char aname[128];
      WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1, aname, sizeof(aname), NULL, NULL);
      IDXGIOutput *out = NULL;
      for (UINT oi = 0; IDXGIAdapter1_EnumOutputs(ad, oi, &out) != DXGI_ERROR_NOT_FOUND; ++oi) {
        IDXGIOutput6 *out6 = NULL;
        if (SUCCEEDED(IDXGIOutput_QueryInterface(out, &ZC_PRB_IID_IDXGIOutput6, (void **)&out6)) && out6) {
          DXGI_OUTPUT_DESC1 d1;
          memset(&d1, 0, sizeof(d1));
          if (SUCCEEDED(IDXGIOutput6_GetDesc1(out6, &d1))) {
            total_outputs++;
            bool is_hdr = (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
                          (d1.BitsPerColor >= 10U && d1.MaxLuminance > 300.0f);
            if (is_hdr) hdr_outputs++;
            char dname[64];
            WideCharToMultiByte(CP_UTF8, 0, d1.DeviceName, -1, dname, sizeof(dname), NULL, NULL);
            printf("[PROBE] hdr_dxgi_output: adapter=\"%s\" dev=%s bpc=%u colorspace=%d max_nits=%.1f hdr10=%d\n",
                   aname, dname, (unsigned)d1.BitsPerColor, (int)d1.ColorSpace,
                   (double)d1.MaxLuminance, is_hdr ? 1 : 0);
          }
          IDXGIOutput6_Release(out6);
        }
        IDXGIOutput_Release(out);
      }
      IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(fac);
  }
  printf("[PROBE] hdr_dxgi: outputs=%d hdr10_outputs=%d\n", total_outputs, hdr_outputs);
  if (SUCCEEDED(hr_co)) CoUninitialize();
#else
  printf("[PROBE] hw_codecs: skipped (non-Win32)\n");
#endif
}

/* =========================================================================
 * Probe 5: Wake-on-LAN 102-Byte Magic Packet + mDNS Socket Bindability
 * ========================================================================= */

static size_t build_wol_magic_packet(const uint8_t mac[6], uint8_t out[102]) {
  memset(out, 0xFF, 6U);
  for (size_t i = 0U; i < 16U; ++i) {
    memcpy(out + 6U + i * 6U, mac, 6U);
  }
  return 102U;
}

static void probe_wol_and_mdns(void) {
  const uint8_t mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t wol[102];
  size_t wlen = build_wol_magic_packet(mac, wol);
  assert(wlen == 102U);
  for (size_t i = 0U; i < 6U; ++i) assert(wol[i] == 0xFFU);
  for (size_t i = 0U; i < 16U; ++i) assert(memcmp(wol + 6U + i * 6U, mac, 6U) == 0);

#ifdef _WIN32
  WSADATA wsa;
  int wsa_rc = WSAStartup(MAKEWORD(2, 2), &wsa);
  bool sock_ok = false;
  bool bind_5353_ok = false;
  bool mcast_join_ok = false;
  int last_err = 0;

  if (wsa_rc == 0) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET) {
      sock_ok = true;
      BOOL reuse = TRUE;
      setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
      struct sockaddr_in addr;
      memset(&addr, 0, sizeof(addr));
      addr.sin_family = AF_INET;
      addr.sin_port = htons(5353);
      addr.sin_addr.s_addr = htonl(INADDR_ANY);
      if (bind(s, (const struct sockaddr *)&addr, sizeof(addr)) == 0) {
        bind_5353_ok = true;
        struct ip_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char *)&mreq, sizeof(mreq)) == 0) {
          mcast_join_ok = true;
        } else {
          last_err = WSAGetLastError();
        }
      } else {
        last_err = WSAGetLastError();
      }
      closesocket(s);
    } else {
      last_err = WSAGetLastError();
    }
    WSACleanup();
  }
  printf("[PROBE] wol_mdns: wol_pkt_bytes=%zu wol_valid=1 wsa_rc=%d udp_sock=%d "
         "bind_5353_reuseaddr=%d mdns_mcast_224_0_0_251=%d last_err=%d (no packets sent)\n",
         wlen, wsa_rc, sock_ok ? 1 : 0, bind_5353_ok ? 1 : 0, mcast_join_ok ? 1 : 0, last_err);
#else
  printf("[PROBE] wol_mdns: wol_pkt_bytes=%zu wol_valid=1\n", wlen);
#endif
}

/* =========================================================================
 * Optional Standalone Black-Box OS Keyboard / Cursor State Check (--check-os-state)
 * (NEVER invoked during ctest)
 * ========================================================================= */

static int check_os_state_readonly(void) {
#ifdef _WIN32
  int stuck = 0;
  const struct {
    int vk;
    const char *name;
  } mod_vks[11] = {
    {VK_CONTROL, "VK_CONTROL"}, {VK_LCONTROL, "VK_LCONTROL"}, {VK_RCONTROL, "VK_RCONTROL"},
    {VK_SHIFT,   "VK_SHIFT"},   {VK_LSHIFT,   "VK_LSHIFT"},   {VK_RSHIFT,   "VK_RSHIFT"},
    {VK_MENU,    "VK_MENU"},    {VK_LMENU,    "VK_LMENU"},    {VK_RMENU,    "VK_RMENU"},
    {VK_LWIN,    "VK_LWIN"},    {VK_RWIN,    "VK_RWIN"}
  };
  for (size_t i = 0U; i < 11U; ++i) {
    SHORT st = GetAsyncKeyState(mod_vks[i].vk);
    if ((st & (SHORT)0x8000) != 0) {
      printf("[OS_STATE] STUCK modifier: %s (0x%04X)\n", mod_vks[i].name, (unsigned)(USHORT)st);
      stuck++;
    }
  }
  for (int vk = 'A'; vk <= 'Z'; ++vk) {
    SHORT st = GetAsyncKeyState(vk);
    if ((st & (SHORT)0x8000) != 0) {
      printf("[OS_STATE] STUCK letter: '%c' (0x%04X)\n", (char)vk, (unsigned)(USHORT)st);
      stuck++;
    }
  }
  RECT clip = {0, 0, 0, 0};
  BOOL got_clip = GetClipCursor(&clip);
  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  bool clip_ok = got_clip && clip.left <= vx && clip.top <= vy &&
                 clip.right >= vx + vw && clip.bottom >= vy + vh;
  CURSORINFO ci;
  memset(&ci, 0, sizeof(ci));
  ci.cbSize = sizeof(ci);
  BOOL got_ci = GetCursorInfo(&ci);
  bool cursor_visible = got_ci && ((ci.flags & CURSOR_SHOWING) != 0U);
  printf("[OS_STATE] stuck_keys=%d clip_unconstrained=%d clip=(%ld,%ld,%ld,%ld) "
         "vscreen=(%d,%d,%d,%d) cursor_visible=%d cursor_flags=0x%lX\n",
         stuck, clip_ok ? 1 : 0, clip.left, clip.top, clip.right, clip.bottom,
         vx, vy, vx + vw, vy + vh, cursor_visible ? 1 : 0,
         got_ci ? (unsigned long)ci.flags : 0UL);
  return (stuck == 0 && clip_ok) ? 0 : 1;
#else
  printf("[OS_STATE] skipped (non-Win32)\n");
  return 0;
#endif
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--check-os-state") == 0) {
    return check_os_state_readonly();
  }
  probe_unicode_ime();
  probe_virtual_display();
  probe_vigem_xinput();
  probe_hw_codecs_and_hdr();
  probe_wol_and_mdns();
  printf("test_periph_feasibility_probe completed (exit 0).\n");
  return 0;
}
