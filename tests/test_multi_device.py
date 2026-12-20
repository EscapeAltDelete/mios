"""Source-level per-device trust regression contracts.

These contracts supplement native compilation and Windows runtime tests.
No hardware success is inferred from their passing.
"""
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
SERVICE = (ROOT / "native/service.mm").read_text(encoding="utf-8")
TRANSPORT = (ROOT / "windows/transport.cpp").read_text(encoding="utf-8")
PURGE = (ROOT / "package/postrm").read_text(encoding="utf-8")


class MultiDeviceContracts(unittest.TestCase):
    def test_each_approved_computer_gets_independent_record(self):
        self.assertIn("static NSString *pairedPeerPath(", SERVICE)
        self.assertIn('stringByAppendingPathComponent:@"peers"', SERVICE)
        self.assertIn("name[64] = '\\0';", SERVICE)
        self.assertIn("writeToFile:pairedPeerPath(directory, peer)", SERVICE)
        self.assertNotIn('writeToFile:[directory stringByAppendingPathComponent:@"peer"]', SERVICE)
        self.assertIn("S_ISDIR(peersInfo.st_mode) && peersInfo.st_uid == 0", SERVICE)
        self.assertIn("(peersInfo.st_mode & 077) == 0", SERVICE)

    def test_existing_private_peer_directory_does_not_prevent_service_restart(self):
        self.assertIn("createDirectoryAtPath:peersPath withIntermediateDirectories:YES", SERVICE)
        self.assertNotIn("createDirectoryAtPath:peersPath withIntermediateDirectories:NO", SERVICE)
        self.assertIn("S_ISDIR(peersInfo.st_mode) && peersInfo.st_uid == 0", SERVICE)
        self.assertIn("(peersInfo.st_mode & 077) == 0", SERVICE)
        self.assertIn("mios daemon startup failed:", SERVICE)

    def test_only_current_peer_records_are_accepted(self):
        self.assertNotIn('stringByAppendingPathComponent:@"peer"', SERVICE)
        self.assertNotIn('L"paired-device.bin"', TRANSPORT)
        self.assertIn("read(record.fd, bytes, sizeof bytes) == 32 && CRYPTO_memcmp(bytes, peer, 32) == 0", SERVICE)
        self.assertIn('require(trustedPeer(record, peer), "Computer is not paired")', SERVICE)

    def test_enrollment_requires_both_approvals_and_preserves_sessions(self):
        self.assertIn("if (windowsConfirmed && ipadApproved && !terminateService)", SERVICE)
        enrollment = SERVICE.split("if (request[1] == MIOS_PAIR)", 1)[1].split("else if (request[1] == MIOS_REVOKE)", 1)[0]
        self.assertNotIn("SIGHUP", enrollment)
        self.assertIn('require(confirmation == 1, "Pairing was not approved on the device")', TRANSPORT)

    def test_revocation_only_removes_matching_computer(self):
        self.assertIn("NSString *record = pairedPeerPath(state, peer);", SERVICE)
        revoke = SERVICE.split("else if (request[1] == MIOS_REVOKE)", 1)[1].split("} else {", 1)[0]
        self.assertIn("PeerRecord::revoke(record.fileSystemRepresentation)", revoke)
        self.assertLess(revoke.index("kill(parent, SIGHUP)"), revoke.index("tlsWrite(tls, &result, 1)"))
        self.assertIn("for (pid_t pid : clients) kill(pid, SIGHUP)", SERVICE)
        self.assertIn("if (!record.linked())", SERVICE)

    def test_pc_pins_the_actual_cert_per_target(self):
        self.assertIn("static std::wstring pairedDeviceName(", TRANSPORT)
        self.assertIn('L"paired-device-"', TRANSPORT)
        self.assertIn('name += L".bin"', TRANSPORT)
        self.assertIn("auto pin = protectedFile(record.c_str())", TRANSPORT)
        self.assertIn("saveProtected(record.c_str(), fingerprint, sizeof fingerprint)", TRANSPORT)
        self.assertIn("pin.size() == 32 && CRYPTO_memcmp(pin.data(), fingerprint, 32) == 0", TRANSPORT)

    def test_windows_revoke_targets_peer_certificate_not_all_pins(self):
        method = TRANSPORT.split("void Transport::forget(", 1)[1]
        self.assertIn("miosFingerprint(certificate, peer)", method)
        self.assertIn("std::wstring name = pairedDeviceName(peer)", method)
        self.assertIn("DeleteFileW(path.c_str())", method)

    def test_root_hide_purge_cleans_old_and_new_records(self):
        self.assertIn('"$state/peer"', PURGE)
        self.assertIn('if [ -d "$state/peers" ]', PURGE)
        self.assertIn('rm -f "$state/peers/"*', PURGE)
        self.assertIn('rmdir "$state/peers"', PURGE)


if __name__ == "__main__":
    unittest.main()
