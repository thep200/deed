#import <Cocoa/Cocoa.h>

#import "widgets/OS9EnvGrid.h"

#include <memory>

namespace core::app { class IEnvironmentRepository; class ISessionRepository; }

// ENV matrix (row=alias, col=env; col 0 = base shown as "Local"); embedded in the Config screen — vends an NSView.
@interface EnvWindowController : NSObject <OS9EnvGridDelegate>
// `owner` keeps the object the two repositories live in alive for as long as this controller.
- (instancetype)initWithEnvRepo:(core::app::IEnvironmentRepository *)envRepo
                        session:(core::app::ISessionRepository *)sessionRepo
                          owner:(std::shared_ptr<void>)owner;
- (NSView *)view;     // build (lazy) + return container to embed
- (void)reload;       // reload from store (kept as is while a failed save is still pending)
- (BOOL)save;         // write edited envs (atomic, plaintext); NO = an env was not written/deleted (toast raised, stays pending)
- (BOOL)hasPendingEdits;   // edits not on disk yet (not saved so far, or a save failed)
- (void)layout;       // re-layout subviews to view's current bounds
@end
