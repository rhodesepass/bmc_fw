import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import types
import unittest
from unittest.mock import AsyncMock, MagicMock, Mock, patch

SPEC = importlib.util.spec_from_file_location("bmc_ble", Path(__file__).parents[1] / "tools/bmc_ble.py")
ble = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ble)


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class AdvertisingTests(unittest.TestCase):
    def test_advertising_policy_and_shutdown(self):
        tests = Path(__file__).resolve().parent
        source = (tests.parent / "main/ble_debug.c").read_text()
        state = source[source.index("static bool hid_notify["):source.index("static uint32_t dropped;")]
        policy = source[source.index("static bool start_advertising("):source.index("static void reset_state(")]
        commands = source[source.index("static esp_err_t cast_command("):source.index("#define HID_READ")]
        reserve = source[source.index("static bool reserve_hci_events("):source.index("esp_err_t ble_debug_init(")]
        stop = source[source.index("static esp_err_t stop_result"):source.index("/* Notifications and ATT")]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "adv_policy_under_test.h").write_text(state + policy + commands + reserve + stop)
            binary = root / "adv"
            for extended in (0, 1):
                subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                                f"-DCONFIG_BT_NIMBLE_EXT_ADV={extended}",
                                "-I", str(root), str(tests / "ble_advertising_host.c"),
                                "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True)


class CommandsTest(unittest.IsolatedAsyncioTestCase):
    def scanner(self, events=None):
        events = [] if events is None else events
        target = types.SimpleNamespace(address="aa:bb")
        adv = types.SimpleNamespace(service_uuids=[ble.SERVICE.upper()])

        def make_scanner(callback):
            scanner = MagicMock()

            async def start():
                events.append("scan-start")
                callback(types.SimpleNamespace(address="cc:dd"), types.SimpleNamespace(service_uuids=[]))
                callback(target, adv)
                callback(types.SimpleNamespace(address="aa:bb"), adv)

            async def stop(*_args):
                events.append("scan-stop")

            scanner.__aenter__.side_effect = start
            scanner.__aexit__.side_effect = stop
            return scanner

        return Mock(side_effect=make_scanner), target

    async def test_connect_keeps_scan_until_services_ready(self):
        for address in (None, "AA:BB"):
            with self.subTest(address=address):
                events = []
                scanner, target = self.scanner(events)
                connection = MagicMock()

                async def enter(_connection):
                    self.assertEqual(events, ["scan-start"])
                    events.append("services-ready")
                    return connection

                connection.__aenter__.side_effect = enter
                module = types.SimpleNamespace(BleakClient=Mock(return_value=connection), BleakScanner=scanner)
                with patch.dict("sys.modules", bleak=module):
                    async with ble.connect_bmc(address, 10, authenticate=False) as client:
                        self.assertIs(client._raw, connection)
                        self.assertEqual(events, ["scan-start", "services-ready", "scan-stop"])
                module.BleakClient.assert_called_once_with(target, timeout=10)
                connection.__aexit__.assert_awaited_once()

    async def test_connect_failure_releases_scan(self):
        events = []
        scanner, _target = self.scanner(events)
        connection = MagicMock()
        connection.__aenter__.side_effect = TimeoutError("services")
        module = types.SimpleNamespace(BleakClient=Mock(return_value=connection), BleakScanner=scanner)
        with patch.dict("sys.modules", bleak=module), self.assertRaisesRegex(TimeoutError, "services"):
            async with ble.connect_bmc(None, 10):
                self.fail("failed connection must not be yielded")
        self.assertEqual(events, ["scan-start", "scan-stop"])

    def client(self, replies):
        return types.SimpleNamespace(
            write_gatt_char=AsyncMock(), read_gatt_char=AsyncMock(side_effect=replies),
            is_connected=True, mtu_size=23,
        )

    async def test_waits_for_worker_not_att_write(self):
        client = self.client([b"BUSY fel", b"OK FEL active"])
        result = await ble.command(client, "fel")
        self.assertEqual(result, "OK FEL active")
        client.write_gatt_char.assert_awaited_once_with(ble.CONTROL, b"fel", response=True)
        self.assertEqual(client.read_gatt_char.await_count, 2)

    async def test_error_is_reported(self):
        with self.assertRaisesRegex(RuntimeError, "unsafe"):
            await ble.command(self.client([b"ERROR unsafe"]), "reset")

    async def test_restore_automatic_advertising(self):
        client = self.client([b"OK mode=slow policy=auto"])
        await ble.command(client, "ble-adv auto")
        client.write_gatt_char.assert_awaited_once_with(ble.CONTROL, b"ble-adv auto", response=True)

    async def test_wifi_ap_cli_waits_for_reply_and_disconnects(self):
        for channel in (None, "1", "6", "11"):
            with self.subTest(channel=channel):
                request = "wifi-ap" if channel is None else f"wifi-ap {channel}"
                args = ["--address", "AA:BB", "wifi-ap"] + ([channel] if channel else [])
                client = self.client([b"BUSY wifi-ap", b'OK {"mode":"ap"}'])
                connection = MagicMock()
                connection.__aenter__.return_value = client
                scanner, _target = self.scanner()
                module = types.SimpleNamespace(BleakClient=Mock(return_value=connection), BleakScanner=scanner)
                passthrough = types.SimpleNamespace(
                    is_epass_advert=ble._load_ble_session().is_epass_advert,
                    parse_manufacturer_data=ble._load_ble_session().parse_manufacturer_data,
                    EncryptedBleClient=lambda raw, **_kw: types.SimpleNamespace(
                        write_gatt_char=raw.write_gatt_char,
                        read_gatt_char=raw.read_gatt_char,
                        is_connected=raw.is_connected,
                        resume=AsyncMock(),
                        _stop_auth_notify=AsyncMock(),
                    ),
                )
                with patch.dict("sys.modules", bleak=module), patch.object(ble, "_load_ble_session", return_value=passthrough), patch("builtins.print") as output:
                    await ble.main_async(ble.parse_args(args))
                client.write_gatt_char.assert_awaited_once_with(ble.CONTROL, request.encode(), response=True)
                self.assertEqual(client.read_gatt_char.await_count, 2)
                connection.__aexit__.assert_awaited_once_with(connection, None, None, None)
                output.assert_called_once_with('OK {"mode":"ap"}')

    async def test_wifi_ap_rejects_other_channels(self):
        client = self.client([])
        for channel in ("2", "01", "1 6"):
            with self.subTest(channel=channel):
                with patch("sys.stderr"), self.assertRaises(SystemExit):
                    ble.parse_args(["wifi-ap", channel])
                with self.assertRaises(ValueError):
                    await ble.command(client, f"wifi-ap {channel}")
        client.write_gatt_char.assert_not_awaited()

    async def test_download_disconnect_is_request_not_proof(self):
        client = self.client([ConnectionError()])
        client.is_connected = False
        self.assertIn("verify ROM", await ble.command(client, "c3-download"))
        with self.assertRaises(ConnectionError):
            await ble.command(self.client([ConnectionError()]), "fel")

    async def test_uart_respects_mtu_and_preserves_bytes(self):
        client = self.client([])
        payload = bytes(range(256))
        await ble.write_uart(client, payload)
        pieces = [call.args[1] for call in client.write_gatt_char.await_args_list]
        self.assertEqual(b"".join(pieces), payload)
        self.assertTrue(all(len(piece) <= 20 for piece in pieces))
        self.assertTrue(all(call.kwargs == {"response": True} for call in client.write_gatt_char.await_args_list))

    async def test_uart_uses_characteristic_size_without_reading_client_mtu(self):
        class Client:
            @property
            def mtu_size(self):
                raise AssertionError("must not read BlueZ client.mtu_size")

        for advertised, expected in ((20, 20), (182, 182), (512, 224), (0, 20), (None, 20)):
            with self.subTest(advertised=advertised):
                client = Client()
                client.services = Mock()
                client.services.get_characteristic.return_value = types.SimpleNamespace(
                    max_write_without_response_size=advertised)
                client.write_gatt_char = AsyncMock()
                payload = bytes(range(256)) * 3
                await ble.write_uart(client, payload)
                calls = client.write_gatt_char.await_args_list
                self.assertEqual(len(calls[0].args[1]), expected)
                self.assertEqual(b"".join(call.args[1] for call in calls), payload)
                self.assertTrue(all(call.kwargs == {"response": True} for call in calls))
                client.services.get_characteristic.assert_called_once_with(ble.UART_RX)

    async def test_prepare_stops_before_download_on_loader_failure(self):
        args = types.SimpleNamespace(uopbridge=__file__, xfel="xfel", port=None)
        with patch.object(ble, "command", AsyncMock(return_value="OK")) as command, \
             patch.object(ble, "wait_fel", AsyncMock(return_value="D1")), \
             patch.object(ble, "run_process", AsyncMock(return_value=(1, "failed"))), \
             patch.object(ble, "wait_bridge", AsyncMock()) as bridge:
            with self.assertRaisesRegex(RuntimeError, "loader failed"):
                await ble.prepare_download(None, args)
            self.assertEqual([call.args[1] for call in command.await_args_list], ["fel"])
            bridge.assert_not_awaited()

    async def test_prepare_never_downloads_without_fel_or_cdc(self):
        args = types.SimpleNamespace(uopbridge=__file__, xfel="xfel", port=None)
        for stage in ("fel", "cdc"):
            with self.subTest(stage=stage), \
                 patch.object(ble, "command", AsyncMock(return_value="OK")) as command, \
                 patch.object(ble, "wait_fel", AsyncMock(return_value="D1", side_effect=TimeoutError("FEL") if stage == "fel" else None)), \
                 patch.object(ble, "run_process", AsyncMock(return_value=(0, "loaded"))) as loader, \
                 patch.object(ble, "wait_bridge", AsyncMock(side_effect=TimeoutError("CDC"))):
                with self.assertRaises(TimeoutError):
                    await ble.prepare_download(None, args)
                self.assertEqual([call.args[1] for call in command.await_args_list], ["fel"])
                if stage == "fel":
                    loader.assert_not_awaited()

    async def test_fel_accepts_d1s_silicon_id(self):
        with patch.object(ble, "run_process", AsyncMock(return_value=(0, "AWUSBFEX soc=0000000018590000"))):
            self.assertIn("1859", await ble.wait_fel("xfel"))

    async def test_rescue_main_never_reconnects_after_rom_request(self):
        args = ble.parse_args(["--address", "AA:BB", "rescue-download", "--uopbridge", __file__])
        client = self.client([b"OK rescue scheduled"])
        client.__aenter__ = AsyncMock(return_value=client)
        client.__aexit__ = AsyncMock(return_value=False)
        events = []

        class Connection:
            async def __aenter__(self):
                return client

            async def __aexit__(self, *_args):
                events.append("close")

        def make_client(*_args, **_kwargs):
            events.append("connect")
            return Connection()

        async def fel(_xfel):
            client.is_connected = False
            client.read_gatt_char.side_effect = AssertionError("BLE read after ROM")
            client.write_gatt_char.side_effect = AssertionError("BLE write after ROM")
            events.append("fel")
            return "D1"

        async def loader(*_args, **_kwargs):
            events.append("load")
            return 0, "loaded"

        async def cdc(_port):
            events.append("cdc")
            return "/dev/ttyACM0"

        async def settle(delay):
            self.assertEqual(delay, 1.5)
            client.write_gatt_char.assert_awaited_once_with(ble.CONTROL, b"rescue-download", response=True)
            events.append("reset-settle")

        scanner, _target = self.scanner()
        module = types.SimpleNamespace(BleakClient=Mock(side_effect=make_client), BleakScanner=scanner)
        passthrough = types.SimpleNamespace(
            is_epass_advert=ble._load_ble_session().is_epass_advert,
            parse_manufacturer_data=ble._load_ble_session().parse_manufacturer_data,
            EncryptedBleClient=lambda raw, **_kw: types.SimpleNamespace(
                write_gatt_char=raw.write_gatt_char,
                read_gatt_char=raw.read_gatt_char,
                is_connected=raw.is_connected,
                resume=AsyncMock(),
                _stop_auth_notify=AsyncMock(),
            ),
        )
        with patch.dict("sys.modules", bleak=module), patch.object(ble, "_load_ble_session", return_value=passthrough), \
             patch.object(ble, "wait_fel", fel), \
             patch.object(ble.asyncio, "sleep", settle), \
             patch.object(ble, "run_process", loader), patch.object(ble, "wait_bridge", cdc), \
             patch.object(ble, "print_download_command") as output:
            await ble.main_async(args)
        client.write_gatt_char.assert_awaited_once_with(ble.CONTROL, b"rescue-download", response=True)
        module.BleakClient.assert_called_once()
        output.assert_called_once_with("/dev/ttyACM0")
        self.assertEqual(events, ["connect", "reset-settle", "fel", "load", "cdc", "close"])

    async def test_rescue_stops_when_loader_fails_without_more_ble(self):
        args = types.SimpleNamespace(uopbridge=__file__, xfel="xfel", port=None)
        client = self.client([b"OK rescue scheduled"])
        with patch.object(ble, "wait_fel", AsyncMock(return_value="D1")), \
             patch.object(ble.asyncio, "sleep", AsyncMock()), \
             patch.object(ble, "run_process", AsyncMock(return_value=(1, "failed"))), \
             patch.object(ble, "wait_bridge", AsyncMock()) as bridge, \
             patch.object(ble, "print_download_command") as output:
            with self.assertRaisesRegex(RuntimeError, "loader failed"):
                await ble.rescue_download(client, args)
        client.write_gatt_char.assert_awaited_once_with(ble.CONTROL, b"rescue-download", response=True)
        bridge.assert_not_awaited()
        output.assert_not_called()

    async def test_rescue_disconnect_is_expected(self):
        client = self.client([ConnectionError()])
        client.is_connected = False
        self.assertIn("verify ROM", await ble.command(client, "rescue-download"))

    async def test_prepare_download_requires_fel_loader_and_cdc(self):
        args = types.SimpleNamespace(uopbridge=__file__, xfel="xfel", port=None)
        events = []

        async def command(_client, request):
            events.append(request)
            return "OK"

        async def fel(_xfel):
            events.append("fel-confirmed")
            return "D1"

        async def loader(*_args, **_kwargs):
            events.append("load")
            return 0, "loaded"

        async def cdc(_port):
            events.append("cdc")
            return "/dev/ttyACM0"

        with patch.object(ble, "command", command), patch.object(ble, "wait_fel", fel), \
             patch.object(ble, "run_process", loader), patch.object(ble, "wait_bridge", cdc):
            await ble.prepare_download(None, args)
        self.assertEqual(events, ["fel", "fel-confirmed", "load", "cdc", "c3-download"])


if __name__ == "__main__":
    unittest.main()
