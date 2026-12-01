"""Short-C0 control retains its manual authority, freshness and queue contract.

Wire-default/readback behavior is executed in the C++ protocol/transport tests;
it must follow the pinned integrations instead of asserting a blanket refusal.
"""
from pathlib import Path
import unittest
ROOT=Path(__file__).resolve().parents[1]
PROTO=(ROOT/"pump/midea_v3_protocol.cpp").read_text()
TCP=(ROOT/"firmware/cottage/src/cottage_midea.cpp").read_text()
SERVICE=(ROOT/"firmware/cottage/src/cottage_midea_service.cpp").read_text()
class ShortC0ControlTests(unittest.TestCase):
 def test_write_stabilization_and_explicit_manual_pilot_unchanged(self):
  write=TCP.split("ReadStatus write_model(",1)[1].split("} // namespace",1)[0]
  self.assertIn("vTaskDelay(pdMS_TO_TICKS(1100))",TCP)
  self.assertIn("ac_control_confirmed(original,fresh,patch)",write)
  self.assertIn("ac_set_state_command(original,patch,2,control)",write)
  self.assertIn('web.on("/api/midea/pilot",HTTP_POST',SERVICE)
  self.assertIn("pilot_matches",SERVICE)
  self.assertIn("previous>0 && now>=previous && now-previous<=90",SERVICE)
  self.assertIn("action?2500u:300u",SERVICE)
  self.assertIn("deferred_for_budget",SERVICE)
  self.assertIn("control_pending.store(true);",SERVICE)
  self.assertIn("at-issued<14",SERVICE)
  self.assertIn("expected_link==cottage_wifi_link_generation()",SERVICE)
  self.assertIn("deferred_for_budget?500u:fast_read_retry?5000u:30000u",SERVICE)
  self.assertIn("const bool poll_missed=!action && !fast_read_retry_used",SERVICE)
  self.assertIn("!fast_read_retry_used",SERVICE)
  self.assertIn("fast_read_retry_used=fast_read_retry;",SERVICE)
  self.assertIn("after_lease-queued<15",SERVICE)
  self.assertIn("expected_link,expected_endpoint,before,queued+15,min_c,max_c",SERVICE)
  self.assertIn("command_window_open(",write)
  self.assertIn("site_settings_endpoint_generation()==expected_endpoint_generation",write)
 def test_unconfirmed_v3_off_schedules_early_read_without_resending(self):
  worker=SERVICE.split("void cottage_midea_service_worker(void*) {",1)[1]
  self.assertIn("const bool unconfirmed_off=action && attempted && cfg.protocol==3 &&",worker)
  self.assertIn("receipt.sent && patch.changed==enevina::midea::ControlPower && !patch.power",worker)
  self.assertIn("result==enevina::midea::ReadStatus::ControlNotConfirmed",worker)
  retry=worker.split("const bool unconfirmed_off=",1)[1].split("ulTaskNotifyTake",1)[0]
  self.assertIn("const bool fast_read_retry=same_identity",retry)
  self.assertIn("within_window && (unconfirmed_off || poll_missed);",retry)
  self.assertNotIn("control_pending.store(true)",retry)
 def test_network_budget_deferral_preserves_precommand_learning_receipt(self):
  worker=SERVICE.split("void cottage_midea_service_worker(void*) {",1)[1]
  deferred=worker.split("deferred_for_budget=repeat;",1)[1].split("xSemaphoreGive(mutex);",1)[0]
  self.assertIn("if((action || attempted) && !deferred_for_budget) {",deferred)
  self.assertIn("last_success.store(0);",deferred)
  self.assertNotIn("last_success.store(sampled_utc);",deferred.split(
      "if((action || attempted) && !deferred_for_budget) {",1)[0])
if __name__=="__main__":unittest.main()
