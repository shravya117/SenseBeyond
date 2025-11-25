import { useEffect, type ReactElement } from "react";
import { BrowserRouter, Route, Routes } from "react-router-dom";

import { AppLayout } from "@/components/layout/AppLayout";
import { useInitialData } from "@/hooks/useInitialData";

import {
  connectWebSocket,
  disconnectWebSocket,
} from "@/services/websocketClient";

import {
  connectCsiWebSocket,
  disconnectCsiWebSocket,
} from "@/services/csiWebSocket";

import { ConfidenceTimelinePage } from "@/pages/ConfidenceTimelinePage";
import { DeviceManagementPage } from "@/pages/DeviceManagementPage";
import { LiveRadarPage } from "@/pages/LiveRadarPage";
import { PredictionsFeedPage } from "@/pages/PredictionsFeedPage";
import { SignalOverviewPage } from "@/pages/SignalOverviewPage";
import { TrainingManagerPage } from "@/pages/TrainingManagerPage";
import { CsiViewerPage } from "@/pages/CsiViewerPage";   // ⭐ Add this


function App(): ReactElement {
  useInitialData();

  useEffect(() => {
    // Connect BOTH websocket channels
    connectWebSocket();      // Predictions WS
    connectCsiWebSocket();   // CSI WS

    return () => {
      disconnectWebSocket();
      disconnectCsiWebSocket();
    };
  }, []);

  return (
    <BrowserRouter>
      <Routes>
        <Route path="/" element={<AppLayout />}>
          <Route index element={<LiveRadarPage />} />
          <Route path="predictions" element={<PredictionsFeedPage />} />
          <Route path="timeline" element={<ConfidenceTimelinePage />} />
          <Route path="devices" element={<DeviceManagementPage />} />
          <Route path="signal" element={<SignalOverviewPage />} />
          <Route path="training" element={<TrainingManagerPage />} />

          {/* ⭐ NEW PAGE FOR LIVE CSI VISUALIZATION */}
          <Route path="csi" element={<CsiViewerPage />} />
        </Route>
      </Routes>
    </BrowserRouter>
  );
}

export default App;
