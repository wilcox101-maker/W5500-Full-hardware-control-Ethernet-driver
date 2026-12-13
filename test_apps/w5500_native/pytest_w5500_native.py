# SPDX-License-Identifier: Apache-2.0
"""On-target W5500 tests via pytest-embedded (pattern: espressif/esp-eth-drivers w5500/test_apps).

Needs: pip install pytest-embedded-idf pytest-embedded-serial-esp; the board on a serial port.
  pytest --target esp32c5 --port <PORT> -k module      # [chip] [spi] [sock] [phy]: module only
  pytest --target esp32c5 --port <PORT> -k network     # [net]: cable to a DHCP network with Internet
"""
import pytest
from pytest_embedded_idf.dut import IdfDut

MODULE_GROUPS = ('chip', 'spi', 'sock', 'phy')


@pytest.mark.parametrize('config', ['default', 'poll_norst'], indirect=True)
def test_w5500_module(dut: IdfDut) -> None:
    for group in MODULE_GROUPS:
        dut.run_all_single_board_cases(group=group, timeout=120)


@pytest.mark.parametrize('config', ['default'], indirect=True)
def test_w5500_network(dut: IdfDut) -> None:
    dut.run_all_single_board_cases(group='net', timeout=120)
