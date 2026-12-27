.. zephyr:code-sample:: gud
   :name: Generic USB Display (GUD)
   :relevant-api: usbd_api display_interface

   Use the display of a board as a USB display for a Linux host.

Overview
********

This sample implements the device side of the GUD (Generic USB Display) `protocol`_ on top of the
USB device support and the :ref:`display API <display_api>`. It turns a Zephyr board with a display
into a small USB display. The Linux ``gud`` `driver`_, available since Linux 5.13, exposes it as a
regular DRM/KMS device, which can show the kernel console, extend a desktop or be drawn to by any
application using DRM.

The protocol consists of vendor requests on the default control pipe, used by the host to query and
configure the display, and of a bulk OUT endpoint for the pixels. The sample reports:

* One connector, a panel that is always connected.
* One mode, with the resolution of the display selected with the ``zephyr,display`` chosen node.
* The RGB565 pixel format, without compression. The driver converts XRGB8888 framebuffers to it.

The host only sends the areas of the screen that changed. An update that does not fit in the buffer
of the sample is split by the host into several transfers. The size of this buffer is set with the
``CONFIG_SAMPLE_GUD_BUFFER_SIZE`` option.

Requirements
************

This sample requires a board with a USB device controller driver using the UDC API and a display
supporting the :c:macro:`PIXEL_FORMAT_RGB_565` or :c:macro:`PIXEL_FORMAT_RGB_565X` pixel format,
selected with the ``zephyr,display`` chosen node.

The host needs a Linux kernel with the ``gud`` driver enabled. The ``modetest`` tool used below is
part of the libdrm tests, provided by the ``libdrm-tests`` package on Debian and Ubuntu.

Building and Running
********************

Build and flash the sample with:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/usb/gud
   :board: stm32h573i_dk/stm32h573xx
   :goals: flash
   :compact:

The sample identifies itself with the Zephyr Project vendor ID and its own :ref:`product ID
<usbd_vid_pid>`, which the ``gud`` driver does not know about. Use the ``new_id`` attribute of the
driver to make it claim the device:

.. code-block:: console

   $ sudo modprobe gud
   $ echo 0x2fe3 0x0014 | sudo tee /sys/bus/usb/drivers/gud/new_id

The driver then registers a new DRM device:

.. code-block:: console

   $ sudo dmesg | grep gud
   [drm] Initialized gud 1.0.0 for 1-1:1.0 on minor 0
   gud 1-1:1.0: [drm] fb0: guddrmfb frame buffer device

A desktop environment may start using the display right away. Without one, show a test pattern with
``modetest``, using the connector ID and the mode listed by the first command:

.. code-block:: console

   $ modetest -M gud -c
   Connectors:
   id   encoder status          name            size (mm)       modes   encoders
   38   39      connected       USB-1           0x0             1       39
     modes:
           index name refresh (Hz) hdisp hss hse htot vdisp vss vse vtot
     #0 320x240 60.00 320 320 320 320 240 240 240 240 4608 flags: ; type: preferred, driver
   $ modetest -M gud -s 38:320x240

Running with native_sim
=======================

The sample can be tried without hardware, using :ref:`USB/IP <usbip>` to attach the virtual USB
device to the host, and an SDL window as display. See :ref:`networking_with_native_sim` to set up
the network interface first.

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/usb/gud
   :board: native_sim/native/64
   :snippets: usbip-native-sim
   :gen-args: -DCONFIG_UHC_BUF_POOL_SIZE=8192
   :goals: run
   :compact:

Then attach the device from another terminal, before using ``new_id`` as described above:

.. code-block:: console

   $ sudo modprobe vhci_hcd
   $ sudo usbip attach -r 192.0.2.1 -b 1-1

References
**********

.. target-notes::

.. _protocol: https://github.com/notro/gud/wiki/GUD-Protocol
.. _driver: https://elixir.bootlin.com/linux/latest/source/drivers/gpu/drm/gud
