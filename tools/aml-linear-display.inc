// Host fixture members for the linear display path. No VNC viewer or AFBC
// buffers are present. A submission to either transport is a test failure.
bool m_afbcFrame = false;
struct
{
  bool Shown() const { return false; }
  void ReturnToLinear() { std::abort(); }
  void Destroy(bool) {}
  uint64_t Present() { std::abort(); }
} m_afbcPresenter;
struct
{
  struct Frame { uint64_t serial, handoff; bool ready, fullscreen; };
  void push_back(Frame) { std::abort(); }
  void clear() {}
} m_afbcPresented;
void TakeAFBCOutcome() {}
void AbandonAFBCScanoutFrame() { m_afbcFrame = false; }
void BeginAFBCScanoutFrame() {}
void StopVncGuiListener() {}
void StartVncGuiListener() {}
int m_vncGuiViewer = -1;
bool m_vncGuiFramePending = false, m_vncGuiWants1080p = false;
