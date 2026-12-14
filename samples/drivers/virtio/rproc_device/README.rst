.. zephyr:code-sample:: virtio-rproc-device
   :name: Virtio devices served to a remoteproc host
   :relevant-api: virtio_dev_interface

   Serve virtio rpmsg and network devices to Linux through a resource table.

Overview
********

The sample serves two virtio devices to a remoteproc host such as Linux,
through the ``zephyr,virtio-rproc`` transport:

* vdev0: rpmsg, served by the application with OpenAMP. It answers the Linux
  ``rpmsg_client_sample`` driver and, in the link test configuration, mounts
  ``/tmp`` of an rpmsgfs server on Linux at ``/rpmsgfs``. The mount waits
  for the server without a bound, however late it starts.
* vdev1: network (``virtio,net-device``), an Ethernet interface with the
  address 192.168.250.2/24; the Linux side is 192.168.250.1.

The link test configuration adds the entropy device
(``virtio,entropy-device``) as a test device: it becomes vdev1 and the network
device vdev2.

The transport builds the resource table at boot, polls the device status the
host writes, and attaches and detaches the function drivers when the host
binds and resets its drivers.

Devicetree
**********

.. code-block:: devicetree

   virtio-rproc {
           compatible = "zephyr,virtio-rproc";
           mboxes = <&mu7 1>, <&mu7 1>;
           mbox-names = "tx", "rx";
           memory-region = <&shmem>;        /* window the host places vrings in */
           resource-table = <&rsc_table>;   /* where the table is published */
           #address-cells = <1>;
           #size-cells = <0>;

           vdev0: vdev@0 {                  /* rpmsg, served by the application */
                   compatible = "zephyr,virtio-rproc-vdev";
                   reg = <0>;
           };

           vdev@1 {
                   compatible = "zephyr,virtio-rproc-vdev";
                   reg = <1>;
                   memory-region = <&virtio_pool>;  /* every buffer lies here */
                   vring-align = <64>;
                   net {
                           compatible = "virtio,net-device";
                           local-mac-address = [02 00 00 95 00 02];
                           driver-mac-address = [02 00 00 95 00 01];
                   };
           };
   };

``reg`` is the index of the vdev in the resource table and must match the
host devicetree. ``vring-align`` must match the alignment the host uses for
that vdev.

Building
********

For the MR-NAVQ95B Cortex-M7, running from NOR flash:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/virtio/rproc_device
   :board: mr_navq95b/mimx9596/m7/flash
   :goals: build

Add ``-DEXTRA_CONF_FILE=overlay-link-test.conf`` for zperf, TCP, the shell,
``kernel reboot``, the rpmsgfs mount and the entropy test device.

The board overlay maps the shared memory non-cacheable and the board
configuration turns cache maintenance off; the build fails if the shared
memory is cacheable without cache maintenance. The M7 has no entropy driver,
so the entropy test device serves ``CONFIG_TEST_CSPRNG_GENERATOR`` data, which
is not random.

Linux side
**********

Linux needs the remoteproc series that registers any virtio device type
described in the resource table and binds it through the devicetree of the
remote processor (vdev nodes with the vring and buffer regions). The Linux
devicetree of the MR-NAVQ95B describes vdev0 to vdev2, with the buffers of
vdev1 and vdev2 in one restricted DMA pool at 0x88300000.

Limits
******

* rpmsg is started once. After a reset of the Linux rpmsg driver it stops
  until the M7 restarts. A file operation on the rpmsgfs mount that was
  waiting for its reply at the moment of the reset fails with ``-ETIMEDOUT``
  after ``CONFIG_FILE_SYSTEM_RPMSGFS_TIMEOUT_MS`` (5 s); later file
  operations fail at once. A message that was being sent at the moment of
  the reset can still reach the old vrings.
* The network and entropy devices recover from a driver reset or rebind
  without a restart of the M7.
