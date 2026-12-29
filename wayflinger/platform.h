#pragma once

inline constexpr char kAidl[] = "waydroid.test.SurfaceFlingerAIDL";
inline constexpr char kLegacy[] = "waydroid.test.SurfaceFlinger";

inline constexpr char kTasks[] = "waydroid.test.TaskController";
enum TaskCommand { OpenTask = 1, BindRoot, CloseTask };
inline constexpr int kTaskId = 1;

int testClient(bool abandon);

int launchTestNamespace(const char* control);
int testDisplay();
int testCards();
int testGles();
int testCapture();
int testProducer();
