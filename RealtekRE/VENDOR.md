# RealtekRE: vendored driver

- **What:** Realtek's official FreeBSD driver for its PCIe Ethernet controllers,
  1G to 10G: RTL8111/8168, RTL8125 (2.5G), RTL8126 (5G), RTL8127 (10G).
- **From:** the FreeBSD port `net/realtek-re-kmod` 1102.01, which builds
  https://github.com/alexdupre/rtl_bsd_drv at commit `5a108ea` (Realtek's
  release with the port maintainer's stability patches, plus his Nov 2026 TX
  completion, TX watchdog and RTL8125 DMA quiesce fixes).
- **License:** BSD-4-clause, in the header of `src/if_re.c`. Its advertising
  clause stays with the source.
- **Files:** `src/if_re.c`, `src/if_rereg.h`, `src/Readme.txt` and
  `src/Makefile.upstream` are upstream at `5a108ea`, except two NextBSD changes:
  - `nextbsd-pnp.patch`: a `MODULE_PNP_INFO` over the driver's own `re_devs[]`
    table, so the kext carries its device ids as PNP metadata, gets a generated
    PCI personality and autoloads (E21 D12). Without it the driver could only be
    loaded by hand.
  - `nextbsd-ipv6-tx-offload.patch`: IPv6 TX checksum and TSO6 descriptors
    (nextbsd/nextbsd#777). Without it the RTL8125 stops transmitting about
    20 s after boot, when IPv6 starts: `RE_ISR_TDU` is set and queued TX
    descriptors are never consumed, until a reinit. The patch:
    - finds the L4 header with `m_copydata()` and steps over IPv6 extension
      headers, instead of reading only the first mbuf;
    - makes the headers of an offloaded frame contiguous before DMA, so the
      TSO, checksum and padding helpers see them;
    - never sends a checksum descriptor with `RL_CS_V6F` and a zero header
      offset (that frame goes out without offload, logged once);
    - in `re_hw_start_unlock_8125`, adds the IPv6 checksum features to
      `if_hwassist` only while `IFCAP_TXCSUM_IPV6` is enabled.
    Proven on an RTL8125 rev 0x05 (ASUS ROG Strix G16CH): stable with IPv6 and
    every offload on, no `hw.re` tunables. Which of these changes is the one
    that matters for that chip isn't isolated; keep them together.
- **Replaces base re(4)** (E21 D14): both are the `re` driver, so only one can
  exist. The kernel no longer compiles base `re` in.

To update: copy the new upstream files over `src/`, re-apply
`nextbsd-pnp.patch` and then `nextbsd-ipv6-tx-offload.patch` (both `patch -p1`
from this directory), and update the commit and version above.
