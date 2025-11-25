import { create } from "zustand";
import type { DeviceStatus } from "@/types/device";
import type { PredictionRecord } from "@/types/prediction";
import type { SignalOverview } from "@/types/signal";
import type { TrainingAnnotation } from "@/types/training";

/* -------------------------------------------------------
   Type for CSI Frames (raw CSI from backend)
   - csi: number[][][] is (ant/channel/subcarrier?) pairs as emitted
------------------------------------------------------- */
export interface CsiFrame {
  type?: "csi";
  mac_address: string;
  timestamp: string;
  sequence_id: number;
  rssi: number;
  noise_floor: number;
  snr?: number;
  csi: number[][][]; // 3D array: outer -> chains/antennas, inner -> subcarriers, innermost -> [real, imag] pairs or similar
}

type ConnectionState = "disconnected" | "connecting" | "connected";

interface AppState {
  /* Predictions */
  predictions: PredictionRecord[];
  latestPrediction?: PredictionRecord;

  /* CSI buffer */
  csiFrames: CsiFrame[];
  latestCsi?: CsiFrame;

  /* Devices, signal, training */
  devices: DeviceStatus[];
  signal?: SignalOverview;
  trainingAnnotations: TrainingAnnotation[];

  heading: number;
  connectionState: ConnectionState;
  fps: number;

  /* Methods */
  setPredictions: (records: PredictionRecord[]) => void;
  addPrediction: (record: PredictionRecord) => void;

  addCsiFrame: (frame: CsiFrame) => void;

  setDevices: (devices: DeviceStatus[]) => void;
  setSignal: (signal: SignalOverview) => void;
  setTrainingAnnotations: (annotations: TrainingAnnotation[]) => void;
  setHeading: (heading: number) => void;
  setConnectionState: (state: ConnectionState) => void;
  setFps: (fps: number) => void;
}

/* -------------------------------------------------------
   STORE (no hardcoded data — empty initial state for live streaming)
------------------------------------------------------- */

export const useAppStore = create<AppState>((set) => ({
  /* Predictions */
  predictions: [],
  latestPrediction: undefined,

  /* CSI buffer */
  csiFrames: [],
  latestCsi: undefined,

  devices: [],
  trainingAnnotations: [],
  heading: 0,
  connectionState: "disconnected",
  fps: 0,

  /* Prediction operations */
  setPredictions: (records) => set(() => ({ predictions: records })),

  addPrediction: (record) =>
    set((state) => {
      const predictions = [record, ...state.predictions].slice(0, 500);
      return { predictions, latestPrediction: record };
    }),

  /* CSI ingestion: keep last 200 frames by default */
  addCsiFrame: (frame) =>
    set((state) => {
      const updated = [frame, ...state.csiFrames].slice(0, 200);
      return { csiFrames: updated, latestCsi: frame };
    }),

  /* Other setters */
  setDevices: (devices) => set(() => ({ devices })),
  setSignal: (signal) => set(() => ({ signal })),
  setTrainingAnnotations: (trainingAnnotations) =>
    set(() => ({ trainingAnnotations })),
  setHeading: (heading) => set(() => ({ heading })),
  setConnectionState: (connectionState) => set(() => ({ connectionState })),
  setFps: (fps) => set(() => ({ fps })),
}));
