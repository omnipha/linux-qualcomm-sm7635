====================================
Goodix SPI fingerprint sensor driver
====================================

Goodix supports its SPI fingerprint sensors in two modes. In the ordinary one,
REE (Rich Execution Environment) mode, the operating system drives the
sensor over SPI and does the imaging itself. In the alternative TEE (Trusted
Execution Environment) mode, a trusted application inside the SoC's secure
world drives the sensor over an SPI bus assigned to that side, and the
operating system never touches the bus at all.

This driver currently supports TEE mode only, which means it handles only the
parts of the hardware that the secure world does not manage for itself: the
supply, the reset line and the interrupt. This driver owns those three and
nothing else. It never sees an image or a byte of sensor traffic, and it has
no route to the trusted application; reaching that is user space's business,
through whichever TEE driver the platform provides.

However, support for REE mode can be added at a later time; see the
"Limitations" section below.

The driver is adapted from the downstream Android Goodix ``gf_spi`` driver.

Hardware resources
~~~~~~~~~~~~~~~~~~

=================== ==========================================================
resource            why the normal world holds it
=================== ==========================================================
``vdd`` regulator   the sensor is unpowered until something enables it
reset line          the secure world expects the part already out of reset
interrupt           finger events have to reach a userspace client
=================== ==========================================================

The driver also carries the name of the trusted application paired with this
sensor, taken from the optional ``firmware-name`` device tree property. That
pairing is board knowledge rather than a property of the part, so it belongs
in the device tree; the driver only reads it and passes it on.

Reset and power-up timing
~~~~~~~~~~~~~~~~~~~~~~~~~

``gf_hw_reset()`` asserts reset, waits 3 ms, and releases it. A caller may
pass a further settle delay to wait once reset is released.

Both short waits use ``usleep_range()`` rather than ``msleep()``. The reset
pulse is 3 ms and the settle after the supply comes up is 10 ms, and both are
below the roughly 20 ms under which ``msleep()`` rounds up to the timer tick:
a nominal 3 ms sleep can become 4 ms or more depending on ``CONFIG_HZ``, which
lengthens every bring-up without making the pulse any more reliable. The
downstream driver this one is adapted from used ``msleep()`` for both.

The upper bounds passed to ``usleep_range()`` are 1 ms above the lower ones,
which lets the timer subsystem coalesce these sleeps with nearby ones instead
of programming an interrupt for each.

User space interface
~~~~~~~~~~~~~~~~~~~~

**/dev/goodix_fp**, a miscdevice, carries ioctls with magic ``'g'``. Fifteen
are defined, inherited from the downstream ABI. The bring-up sequence a client
actually needs is four of them, in this order and under a single open:

===== ========================= == ==========================================
order ioctl                     nr effect
===== ========================= == ==========================================
1     ``GF_IOC_ENABLE_POWER``   7  enable the regulator
2     ``GF_IOC_RESET``          2  pulse the reset line
3     ``GF_IOC_ENABLE_SPI_CLK`` 5  permit the secure world's SPI traffic
4     ``GF_IOC_ENABLE_IRQ``     3  start delivering finger events
===== ========================= == ==========================================

Closing the descriptor undoes all of it, so a client has to hold the device
open for as long as it wants the sensor alive. The remaining ioctls exist for
the Android HAL's benefit and are not needed to drive the sensor.

**/sys/.../firmware_name** reports the ``firmware-name`` property, so a client
does not have to read the device tree itself. Reading it fails with
``-ENODATA`` when the property is absent.

**A netlink socket**, protocol 25, carries a one-byte event
``GF_NET_EVENT_IRQ`` (1) sent from the interrupt handler. That is the whole
protocol: the message says an interrupt happened and nothing more. What
happened is a question only the trusted application can answer, so a client
learns it by asking the application rather than the driver. Each interrupt
also takes a 2-second wakeup event, so a finger landing on a suspended device
keeps the system up long enough for the client to service it.

Limitations
~~~~~~~~~~~

The netlink protocol number and the ioctl surface are both inherited from the
downstream driver rather than designed here. Protocol 25 is unassigned in
``include/uapi/linux/netlink.h``, which stops at ``NETLINK_SMC`` (22), and a
finger-down event is an input event that the input subsystem could carry
instead. Neither is settled.

REE mode is not implemented. Adding it means porting over the SPI transfer and
image scanning code the downstream driver builds under ``SUPPORT_REE_SPI``,
which the source this one is adapted from does not carry at all.

Only capacitive parts from Goodix's GF range have been tested. The GW
in-display optical range can be served as well: Goodix drive both ranges from
a single downstream source, and the in-display copies differ from the
capacitive ones mostly in board power and pin configuration rather than in
anything the driver itself does.

The downstream display notifier is not carried over. Its role is to wake the
display panel as soon as a finger lands while the screen is off, overlapping
display wake with finger matching to reduce the perceived latency; it does not
serve the fingerprint sensor itself. Reinstating it would mean using
``drm_panel_follower`` rather than the display APIs downstream binds to.

Oplus G7 (``G_OPTICAL_G7``) TZ-internal HAL protocol
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

On SM8450 / realme GT 2 Pro (``goodixfp`` TA), image capture and biometric
matching stay inside TrustZone; userspace communicates via QSEECOM
(``/dev/teepriv0`` + ``/dev/tee0``) using a 40-byte ``tz_app_cmd_handler``
request envelope and a 48-byte ``gf_modules_cmd_entry_point`` buffer header
(``u32 reset_flag``, ``u32 target``, ``u32 cmd_id``, ``u32 errno``), backed
by ``tools/qseecom_fs_listener.py`` (FS ``0xa`` and GPFS ``0x7000``).

``TARGET_FPCORE`` (``1000``) dispatches commands ``0..18`` (``>18`` returns
``1072`` ``GF_ERROR_UNKNOWN_CMD``):

- Startup/group: ``0=SET_ACTIVE_GROUP`` (440B: ``+48 u32 group_id``, ``+52``
  NUL-terminated 256B storage path), ``7=ENUMERATE`` (264B: ``+48 u32 count``,
  ``+52 u32[10] gids``, ``+92 u32[10] fids``), ``10=SET_HMAC_KEY`` (432B:
  ``+48 u8[256] key``), ``11=SCREEN_STATE`` (184B: ``+48 u32 state``, ``+52``
  ``u32 notify_flag``), ``13=INIT_FINISHED`` (48B), ``14=GENERATE_CHALLENGE`` /
  ``15=REVOKE_CHALLENGE`` (184B: ``+48 u64 challenge``), ``5=GET_AUTH_ID`` /
  ``16=INVALIDATE_AUTH_ID`` (184B: ``+48 u64 auth_id``).
- Enroll flow: ``2=PRE_ENROLL`` (184B: ``+48 u64 challenge``), ``3=ENROLL``
  (256B: ``+48 u32 group_id``, ``+53 hw_auth_token_t[69]``), ``4=POST_ENROLL``
  (48B), ``9=SAVE_TEMPLATES`` (184B: ``+48 u32 gid``, ``+52 u32 fid``),
  ``6=REMOVE`` (272B).
- Authenticate flow: ``1=AUTHENTICATE`` (200B: ``+48 u32 group_id``, ``+56``
  ``u64 operation_id``), ``8=CANCEL`` (48B), ``12=POST_AUTHENTICATE``
  (200B/336B: study/template-update on match), ``17=AUTHENTICATE_END`` (200B:
  ``+48 err``, ``+52 fid``, ``+56 retry_cnt``, out ``+64 u64 lockout_ms``,
  updates ``auth_att.so``), ``18=RESET_LOCKOUT`` (248B: ``+48 HAT[69]``).

Between ``AUTHENTICATE`` and match evaluation (reference skeleton in
``tools/goodix_g7_hal.py``), userspace runs:

1. ``sensor_wakeup`` (``1002,9``, 256B), display HBM ON via
   ``tools/s6e3hc3_hbm.py``, ``algo_update_sensor_ids`` (``1001,101``, 200B).
2. ``sensor_capture_img`` (``1002,3``, 360B), wait Netlink proto 25 IRQ /
   ``sensor_get_irq_type`` (``1002,5``, 256B), ``delmar_sensor_read_image``
   (``1002,101``, 512B), display HBM OFF.
3. ``algo_authenticate`` (``1001,2``, 576B: ``+48 retry``, ``+56 auth_type``,
   ``+105 0x02000000``, ``+288 sensor_ids``, ``+296 check_finger_up``, ``+300``
   ``screen_state``; returns matched ``fid`` at ``+64`` and 69B HAT at ``+80``),
   then ``algo_destroy_auth_cmd`` (``1001,105``, 48B), ``cancel`` /
   ``authenticate_end``, and ``sensor_sleep`` (``1002,8``, 64B).

Probed read-only with ``tools/goodix_g7_hal.py`` on ``mb009``
(``7.3.0-g425db4ed8302-dirty``, ``2026-12-11``) with zero enrolled templates:
init/group/enumerate/capture steps all return ``errno=0 (GF_SUCCESS)``, and
``algo_authenticate`` (``1001,2``) returns ``errno=1004 (GF_ERROR_BAD_PARAMS)``
from ``algo_do_authenticate`` when the TZ finger list is empty.

Keymaster HMAC Key Provisioning and ``hw_auth_token_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``keymaster64`` (``keymaster_a`` ELF64) command ``517`` (``0x205``,
``GET_AUTH_TOKEN_KEY``) with ``auth_type=2`` (``HW_AUTH_FINGERPRINT``) is
directly reachable from REE userspace over ``/dev/tee0`` provided ``goodixfp``
is already loaded over ``/dev/teepriv0`` (otherwise ``keymaster64`` returns
``status=0xff000ffc``). ``keymaster64`` resolves ``fpta_name="goodixfp"``,
retrieves the 32-byte HMAC session key inside TZ, and wraps it with
``qsee_encapsulate_inter_app_message("goodixfp", ...)`` into a 256-byte
response (``+0 u32 status=0``, ``+4 u32 offset=12``, ``+8 u32 len=152``,
opaque inter-app ciphertext). ``tools/goodix_g7_hal.py set-hmac-key`` forwards
those 256 bytes untouched into ``CMD_FPCORE_SET_HMAC_KEY`` (``1000,10``, 432B,
offset ``+48``), where ``goodixfp`` runs ``qsee_decapsulate_inter_app_message``
and keeps the key strictly in TZ RAM (both steps return ``GF_SUCCESS`` on
``mb009``).

Because REE never receives plaintext HMAC key material from ``(517, 2)``,
production ``hw_auth_token_t`` (69B: ``<BQQQ`` version/challenge/user_id/auth_id,
``>IQ`` BE auth_type/timestamp_ms, ``hmac[32]`` over bytes ``[0:37]``) signatures
must come from a TZ Keymaster key holder. Standalone Gatekeeper TAs do not
exist on ``mb009``; Gatekeeper resides inside ``keymaster64`` (``0x21001``
``GK_ENROLL_TEE`` / ``0x21002`` ``GK_VERIFY_TEE`` CBOR). On stock ``SM8450``,
``qseecomd`` serves ``librpmb.so`` on listener ``0x2000`` over UFS WLUN ``0xC4``
(``/dev/bsg/0:0:0:49476``) via ``SG_IO`` ``SECURITY PROTOCOL OUT/IN``
(``0xB5``/``0xA2``, protocol ``0xEC``, clearing ``UNIT ATTENTION`` via
``REQUEST SENSE`` ``0x03``). Mainline ``qcom_scm_qseecom_listener_register``
rejects stock's unaligned ``0x6400``-byte RPMB buffer with ``-EINVAL`` (``-22``),
requiring a 4 KiB-aligned ``0x7000``-byte (28,672 B) buffer.

In ``keymaster_a``, ``open_storage_platform`` (``0x1a028``) is called from
``process_request`` (``0x0a154``) for all Gatekeeper TEE commands
(``0x21001..0x21004``). It queries ``qsee_query_rpmb_enablement`` (``1`` on
``SM8450``) and calls ``qsee_stor_device_init(3, 0, ...)`` (hardcoded device ID
``3`` = RPMB listener ``0x2000`` / UFS WLUN ``0xC4``). When ``0x2000``
succeeds, it opens/adds ``KMTB`` (40 sectors) and ``GK22`` (24 x 512 B =
``12,288`` B), sets ``use_rpmb=1`` (``0x51bb8``) and ``init_done=1``
(``0x51bb9``), and routes ``gk_storage_platform_init`` (``0x19b58``) /
``gk_write_platform`` (``0x19a08``) through ``qsee_stor_read_sectors`` /
``qsee_stor_write_sectors``. Only if ``qsee_query_rpmb_enablement`` returns
``0``, ``qsee_stor_device_init`` returns ``-21``, or ``is_secure_boot_enabled``
(``0x19f9c``, ``(qsee_get_secure_state & 0x67) == 0x40``) is false does it
fall back to ``qsee_sfs_open("gk_sfs_file")`` (otherwise logging
``"!!! secboot device && rpmb error, BAILING OUT !!!"`` and returning
``-10001``); no shared-memory, ext4/GPFS (``0xa``/``0x7000``), or alternate WLUN
backend exists in ``keymaster_a``, and on ``SM8450`` QSEE ``qsee_sfs_*`` never
routes ``gk_sfs_file`` through REE ``0xa``/``0x7000`` (returning ``status=-30``
from ``gk_storage_init`` on a fresh session without ``0x2000``). Stock Android
never runs ``gk_*`` without RPMB (``persist.vendor.rpmb.enable.state=1``,
``qseecomd`` ``librpmb.so`` serving ``0x2000`` over ``/dev/bsg/0:0:0:49476``).

Once ``0x2000`` is registered, ``keymaster64`` caches ``init_done``,
``use_rpmb=1``, and the ``GK22`` buffer in TZ RAM for the rest of the boot.
With ``tools/qseecom_fs_listener.py --rpmb-mode readonly`` (``0x2000``
``28,672`` B, forwarding only ``0x102`` read frames ``0x0002``/``0x0004`` to
``/dev/bsg/0:0:0:49476`` and refusing ``0x103`` writes), ``gk_storage_init``
succeeds on ``mb009`` (reading 48 frames / ``12,288`` B of ``GK22`` from
``0x006c``/``0x008e``) and ``GK_ENROLL_TEE`` no longer returns ``-30``; it
stops at ``0x103`` (``addr=0x006e``, ``blk_cnt=2``, ``wc=37241``) returning
``status=-1`` (``0xffffffff``) in ``readonly`` mode or ``status=-9``
(``0xfffffff7``, TZ RPMB ``0x0300`` MAC verification failure) under synthetic
``--rpmb-mode virtual`` responses because the 256-bit RPMB authentication key
is hardware-fused inside SoC/UFS and not extractable to REE.

**Decision (`#58 <https://github.com/omnipha/linux-qualcomm-sm8450/issues/58>`_):**
Gatekeeper HAT minting stays disabled without hardware RPMB writes, and the
``goodixfp`` HAT chain is marked ``blocked-at-0x21001`` (``tools/goodix_g7_hal.py``
``enroll`` and ``reset-lockout`` honestly report the blocker). Unblocking
``0x21001`` in the future would require an explicit owner-approved policy
decision to forward authenticated ``0x103`` frames to physical UFS WLUN
``0xC4`` (which mutates persistent RPMB state and increments the monotonic RPMB
write counter). On clean/non-locked config (``gf_config[28] == 0``),
``goodixfp`` skips ``fpcore_validate_auth_token`` during
``CMD_FPCORE_RESET_LOCKOUT`` (``1000,18`` -> ``GF_SUCCESS``).
