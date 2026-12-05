"""The relay role's policy: what the board lets a hub reach (RelayPolicy.h)."""
import ipaddress

import pytest

from waveshare_host import relay


def v4(addr):
    return ipaddress.IPv4Address(addr).packed


def v6(addr):
    return ipaddress.IPv6Address(addr).packed


def test_normalize_host():
    assert relay.normalize_host("WWW.YouTube.COM.") == "www.youtube.com"


@pytest.mark.parametrize("host", [
    "youtube.com", "www.youtube.com", "rr3---sn-abc.googlevideo.com", "i.ytimg.com",
    "youtubei.googleapis.com", "youtu.be", "yt3.ggpht.com", "www.youtube-nocookie.com",
])
def test_youtube_hosts_on_443(host):
    assert relay.allowed(host, 443)


@pytest.mark.parametrize("host,port", [
    ("www.youtube.com", 80),
    ("www.youtube.com", 22),
    ("example.com", 443),
    ("evilyoutube.com", 443),          # not under youtube.com
    ("youtube.com.evil.net", 443),
    ("142.250.1.1", 443),              # addresses, never
    ("[2607:f8b0::1]", 443),
    ("::1", 443),
    ("", 443),
    ("you tube.com", 443),
    ("WWW.YOUTUBE.COM", 443),          # the caller normalizes first
])
def test_refused(host, port):
    assert not relay.allowed(host, port)


@pytest.mark.parametrize("addr,public", [
    ("142.250.183.14", True),
    ("8.8.8.8", True),
    ("10.0.0.1", False),
    ("192.168.1.21", False),
    ("172.16.0.1", False),
    ("172.32.0.1", True),
    ("127.0.0.1", False),
    ("169.254.1.1", False),
    ("100.64.0.1", False),              # CGNAT, Tailscale
    ("100.128.0.1", True),
    ("0.0.0.0", False),
    ("224.0.0.1", False),
    ("255.255.255.255", False),
    ("192.0.2.1", False),
    ("198.18.0.1", False),
    ("203.0.113.5", False),
])
def test_public_v4(addr, public):
    assert relay.public_v4(v4(addr)) is public


@pytest.mark.parametrize("addr,public", [
    ("2607:f8b0:4002:c00::5d", True),
    ("::1", False),
    ("::", False),
    ("::ffff:192.168.1.1", False),      # mapped: the IPv4 rules
    ("::ffff:142.250.1.1", True),
    ("64:ff9b::10.0.0.1", False),       # NAT64
    ("64:ff9b::8.8.8.8", True),
    ("2002:c0a8:0101::1", False),       # 6to4 of 192.168.1.1
    ("fd00::1", False),
    ("fe80::1", False),
    ("ff02::1", False),
    ("2001:db8::1", False),
])
def test_public_v6(addr, public):
    assert relay.public_v6(v6(addr)) is public
