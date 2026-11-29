# In-process commit-hint notifier with coalescing delivery.
centurion_engine_add_module(notify
  LAYER lib
  INTERFACES notify.cppm
  SOURCES notify.cpp)
