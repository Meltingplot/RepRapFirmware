// Test stand-in: the object model tables compile to rows without functions
#pragma once
enum class ObjectModelEntryFlags : uint8_t { none, live, liveNotPanelDue };
struct ObjectModelTableEntry { const char *name; int func; ObjectModelEntryFlags flags; };
struct ObjectModelArrayTableEntry { void *lock; int count; int value; };
class ObjectModel { public: virtual ~ObjectModel() noexcept { } };
#define INHERIT_OBJECT_MODEL						: public ObjectModel
#define DECLARE_OBJECT_MODEL						static const ObjectModelTableEntry objectModelTable[]; static const uint8_t objectModelTableDescriptor[];
#define DECLARE_OBJECT_MODEL_WITH_ARRAYS			DECLARE_OBJECT_MODEL static const ObjectModelArrayTableEntry objectModelArrayTable[];
#define DEFINE_GET_OBJECT_MODEL_TABLE(_class)
#define DEFINE_GET_OBJECT_MODEL_ARRAY_TABLE(_class)
#define OBJECT_MODEL_FUNC_BODY(...)					0
#define OBJECT_MODEL_FUNC_IF_BODY(...)				0
#define OBJECT_MODEL_FUNC_ARRAY(...)				0
#define OBJECT_MODEL_ARRAY_COUNT_BODY(...)			0
#define OBJECT_MODEL_ARRAY_COUNT_NOSELF(...)		0
#define OBJECT_MODEL_ARRAY_VALUE_BODY(...)			0
