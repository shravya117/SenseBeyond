import { useAppStore } from "@/store/useAppStore";

export function CsiViewerPage() {
  const csi = useAppStore((s) => s.csiFrames);

  return (
    <div className="p-4">
      <h1 className="text-xl font-bold">Live CSI Stream</h1>
      <p className="text-gray-600 mb-4">Showing latest CSI JSON frames</p>

      <div className="space-y-3 h-[70vh] overflow-y-scroll bg-black text-green-400 p-4 rounded">
        {csi.slice().reverse().map((frame, i) => (
          <pre key={i}>{JSON.stringify(frame, null, 2)}</pre>
        ))}
      </div>
    </div>
  );
}
