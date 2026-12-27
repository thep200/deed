#import "windows/EnvWindowController.h"
#import "app/AppStrings.h"
#import "app/OS9Lifecycle.h"
#import "dialogs/OS9Dialog.h"
#import "widgets/OS9EnvGrid.h"
#import "widgets/OS9Toast.h"

#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/app/persistence_repositories.hpp" // IEnvironmentRepository/ISessionRepository + Environment/EnvKey

// Col 0 = reserved "Global" base: editable here, hidden from dropdown, always merged under active env,
// protected (no delete/rename). Other envs = normal deletable columns (name == file).
static NSString *Key(NSString *env, NSString *alias) {
    return [NSString stringWithFormat:@"%@\t%@", env, alias];
}
static NSString *GlobalEnvName(void) { return @(core::kGlobalEnvName); }

@implementation EnvWindowController {
    std::shared_ptr<void> _owner;                    // the CoreApiClient both repos point into
    core::app::IEnvironmentRepository *_envRepo;     // lives in _owner
    core::app::ISessionRepository *_sessionRepo;     // lives in _owner
    OS9EnvGrid *_grid;

    NSMutableArray<NSString *> *_envNames;  // index 0 = reserved "Global" (pinned, protected)
    NSMutableArray<NSString *> *_aliases;
    NSMutableDictionary<NSString *, NSString *> *_values; // Key(env,alias) -> value
    NSMutableSet<NSString *> *_dirtyEnvs;
    NSMutableSet<NSString *> *_removedEnvs; // envs whose file to delete on save (rename/delete)
    NSMutableSet<NSString *> *_unreadableEnvs; // file is there but did not load: shown empty, never written
    NSMutableSet<NSString *> *_secretAliases; // aliases marked "secret" (per-alias flag)
}

- (instancetype)initWithEnvRepo:(core::app::IEnvironmentRepository *)envRepo
                        session:(core::app::ISessionRepository *)sessionRepo
                          owner:(std::shared_ptr<void>)owner {
    if ((self = [super init])) {
        _owner = std::move(owner);
        _envRepo = envRepo;
        _sessionRepo = sessionRepo;
        _envNames = [NSMutableArray array];
        _aliases = [NSMutableArray array];
        _values = [NSMutableDictionary dictionary];
        _dirtyEnvs = [NSMutableSet set];
        _removedEnvs = [NSMutableSet set];
        _unreadableEnvs = [NSMutableSet set];
        _secretAliases = [NSMutableSet set];
    }
    return self;
}

- (NSView *)view {
    if (_grid) return _grid;
    _grid = [[OS9EnvGrid alloc] initWithFrame:NSMakeRect(0, 0, 700, 360)];
    _grid.delegate = self;
    _grid.protectedFirstColumn = YES;   // col 0 = reserved "Global"
    return _grid;
}

- (void)layout { [_grid layout]; }

- (void)pushToGrid {
    _grid.envNames = _envNames;
    _grid.aliases = _aliases;
    [_grid reloadData];
}

- (void)reload {
    OS9SafeEndEditing(_grid.window, nil);
    [self view];
    // Edits a failed save left pending exist only in memory: keep them so the next save can retry.
    if (_dirtyEnvs.count == 0 && _removedEnvs.count == 0) [self loadFromStore];
    [self pushToGrid];
}

- (void)loadFromStore {
    [_envNames removeAllObjects];
    [_aliases removeAllObjects];
    [_values removeAllObjects];
    [_dirtyEnvs removeAllObjects];
    [_removedEnvs removeAllObjects];
    [_unreadableEnvs removeAllObjects];
    [_secretAliases removeAllObjects];
    if (!_envRepo) return;

    // Global pinned first (list() hides it); file created lazily on first dirty save.
    [_envNames addObject:GlobalEnvName()];
    for (const auto &n : _envRepo->list())
        [_envNames addObject:[NSString stringWithUTF8String:n.c_str()]];

    NSMutableArray<NSString *> *aliasOrder = [NSMutableArray array];
    NSMutableArray<NSString *> *unreadable = [NSMutableArray array];
    for (NSString *env in _envNames) {
        core::Environment e;
        try { e = _envRepo->load(env.UTF8String); }
        catch (...) {
            // Global has no file until its first save: only a file that is there counts as unreadable.
            if (![env isEqualToString:GlobalEnvName()] || _envRepo->exists(env.UTF8String)) [unreadable addObject:env];
            continue;
        }
        for (const auto &k : e.keys) {
            NSString *alias = [NSString stringWithUTF8String:k.key.c_str()];
            if (![aliasOrder containsObject:alias]) [aliasOrder addObject:alias];
            _values[Key(env, alias)] = [NSString stringWithUTF8String:k.value.c_str()];
            if (k.secret) [_secretAliases addObject:alias];   // secret if any env marks it
        }
    }
    [_aliases addObjectsFromArray:aliasOrder];
    [_unreadableEnvs addObjectsFromArray:unreadable];
    if (unreadable.count)
        [self showToast:[NSString stringWithFormat:StrFmtEnvLoadFailed, [unreadable componentsJoinedByString:@", "]]
                   kind:2];
}

- (BOOL)save {
    if (!_envRepo) return YES;
    OS9SafeEndEditing(_grid.window, nil);
    [_grid commitEditing];
    NSMutableArray<NSString *> *failed = [NSMutableArray array];
    NSMutableSet<NSString *> *unwritten = [NSMutableSet set];
    for (NSString *env in _dirtyEnvs) {
        if ([_removedEnvs containsObject:env] || [_unreadableEnvs containsObject:env]) continue;
        core::Environment e;
        e.name = env.UTF8String;
        for (NSString *alias in _aliases) {
            core::EnvKey k;
            k.key = alias.uppercaseString.UTF8String;   // variables always stored UPPER
            k.enabled = true;
            k.value = (_values[Key(env, alias)] ?: @"").UTF8String;
            k.secret = [_secretAliases containsObject:alias];   // per-alias flag, mirrored into every env
            e.keys.push_back(k);
        }
        try { _envRepo->save(e); continue; }
        catch (const std::exception &ex) { [failed addObject:[NSString stringWithFormat:@"%@: %@", env, @(ex.what())]]; }
        catch (...) { [failed addObject:env]; }
        [unwritten addObject:env];
    }
    // A rename is "write new, remove old": while a write is pending the old file may be the only copy.
    NSMutableSet<NSString *> *unremoved = [_removedEnvs mutableCopy];
    if (unwritten.count == 0) {
        NSSet<NSString *> *written = [self listedEnvNames];
        NSMutableSet<NSString *> *left = [NSMutableSet set];
        NSMutableDictionary<NSString *, NSString *> *why = [NSMutableDictionary dictionary];
        for (NSString *env in _removedEnvs) {
            if ([self fileOfRemovedEnv:env isLiveIn:written]) { [unremoved removeObject:env]; continue; }
            try { _envRepo->remove(env.UTF8String); }
            catch (const std::exception &ex) {
                [left addObject:env];
                why[env] = [NSString stringWithUTF8String:ex.what()] ?: @"unknown error";
            }
            catch (...) { [left addObject:env]; }
        }
        // remove() throws with the reason; an env that is still listed without one was not deleted either.
        [left unionSet:[self listedEnvNames]];
        [unremoved intersectSet:left];
        for (NSString *env in unremoved) {
            NSString *line = [NSString stringWithFormat:StrFmtEnvRemoveFailed, env];
            [failed addObject:why[env] ? [NSString stringWithFormat:@"%@ (%@)", line, why[env]] : line];
        }
    }
    [_dirtyEnvs setSet:unwritten];
    [_removedEnvs setSet:unremoved];
    if (failed.count)
        [self showToast:[NSString stringWithFormat:StrFmtEnvSaveFailed, [failed componentsJoinedByString:@"; "]] kind:2];
    return failed.count == 0;
}

- (BOOL)hasPendingEdits { return _dirtyEnvs.count > 0 || _removedEnvs.count > 0; }

- (NSSet<NSString *> *)listedEnvNames {
    NSMutableSet<NSString *> *names = [NSMutableSet set];
    try {
        for (const auto &n : _envRepo->list())
            if (NSString *name = [NSString stringWithUTF8String:n.c_str()]) [names addObject:name];
    } catch (...) {}
    return names;
}

// YES = removing this name would delete a live env: same name, or a case twin sharing its file (both listed = two files).
- (BOOL)fileOfRemovedEnv:(NSString *)env isLiveIn:(NSSet<NSString *> *)listed {
    for (NSString *live in _envNames) {
        if ([live isEqualToString:env]) return YES;
        if ([live caseInsensitiveCompare:env] == NSOrderedSame &&
            !([listed containsObject:live] && [listed containsObject:env])) return YES;
    }
    return NO;
}

// Case-insensitive: two names differing only in case are one file on a case-insensitive volume.
- (BOOL)envNameTaken:(NSString *)name except:(NSString *)own {
    for (NSString *n in _envNames)
        if (![n isEqualToString:own] && [n caseInsensitiveCompare:name] == NSOrderedSame) return YES;
    return NO;
}

// An env whose file did not load shows empty cells: writing or renaming it would replace the values still in the file.
- (BOOL)refuseUnreadableEnv:(NSString *)env {
    if (![_unreadableEnvs containsObject:env]) return NO;
    [self showToast:[NSString stringWithFormat:StrFmtEnvLoadFailed, env] kind:2];
    return YES;
}

#pragma mark OS9EnvGridDelegate

- (NSString *)envGrid:(OS9EnvGrid *)g valueForAlias:(NSString *)alias env:(NSString *)env {
    return _values[Key(env, alias)] ?: @"";
}

- (void)envGrid:(OS9EnvGrid *)g setValue:(NSString *)val forAlias:(NSString *)alias env:(NSString *)env {
    if ([self refuseUnreadableEnv:env]) { [g reloadData]; return; }
    _values[Key(env, alias)] = val;
    [_dirtyEnvs addObject:env];
    [_removedEnvs removeObject:env];
    [g reloadData];
}

- (BOOL)envGrid:(OS9EnvGrid *)g isSecretForAlias:(NSString *)alias {
    return [_secretAliases containsObject:alias];
}

- (void)envGrid:(OS9EnvGrid *)g setSecret:(BOOL)secret forAlias:(NSString *)alias {
    if (secret) [_secretAliases addObject:alias];
    else [_secretAliases removeObject:alias];
    // Flag lives in every env's copy of this key -> mark all (non-removed) envs dirty.
    for (NSString *env in _envNames)
        if (![_removedEnvs containsObject:env]) [_dirtyEnvs addObject:env];
    [self save];   // enc/de-enc this alias NOW, not on Back
}

- (void)envGrid:(OS9EnvGrid *)g renameAlias:(NSString *)oldAlias to:(NSString *)newAlias {
    newAlias = [newAlias uppercaseString];               // variables always stored UPPER
    if ([newAlias isEqualToString:oldAlias]) return;     // uppercased matches old name -> no change
    if ([_aliases containsObject:newAlias]) {
        [self errorDialog:[NSString stringWithFormat:StrFmtAliasExists, newAlias]];
        return;
    }
    for (NSString *env in _envNames) {
        NSString *ov = _values[Key(env, oldAlias)];
        if (ov != nil) {
            _values[Key(env, newAlias)] = ov;
            [_values removeObjectForKey:Key(env, oldAlias)];
            [_dirtyEnvs addObject:env];
        }
    }
    NSInteger idx = [_aliases indexOfObject:oldAlias];
    if (idx != NSNotFound) _aliases[idx] = newAlias;
    if ([_secretAliases containsObject:oldAlias]) {   // carry the secret flag to the new name
        [_secretAliases removeObject:oldAlias];
        [_secretAliases addObject:newAlias];
    }
    [self pushToGrid];
    [self warnVarRename:oldAlias];
}

- (void)envGrid:(OS9EnvGrid *)g renameEnv:(NSString *)oldEnv to:(NSString *)newEnv {
    if ([oldEnv isEqualToString:GlobalEnvName()]) return;   // reserved base
    if ([self refuseUnreadableEnv:oldEnv]) return;
    if ([self envNameTaken:newEnv except:oldEnv]) {
        [self errorDialog:[NSString stringWithFormat:StrFmtEnvExists, newEnv]];
        return;
    }
    for (NSString *alias in _aliases) {
        NSString *ov = _values[Key(oldEnv, alias)];
        if (ov != nil) {
            _values[Key(newEnv, alias)] = ov;
            [_values removeObjectForKey:Key(oldEnv, alias)];
        }
    }
    NSInteger idx = [_envNames indexOfObject:oldEnv];
    if (idx != NSNotFound) _envNames[idx] = newEnv;
    [_dirtyEnvs addObject:newEnv];
    [_removedEnvs removeObject:newEnv];   // renamed back, or onto a deleted env's name: that file is written, not removed
    [_removedEnvs addObject:oldEnv];   // delete old file on save
    // Update activeEnv if it matches.
    if (_sessionRepo && _sessionRepo->getActiveEnv() == std::string(oldEnv.UTF8String))
        _sessionRepo->setActiveEnv(newEnv.UTF8String);
    [self pushToGrid];
}

- (void)envGrid:(OS9EnvGrid *)g addEnvNamed:(NSString *)name {
    if (!name.length || [self envNameTaken:name except:nil]) return;   // grid already validated; guard again
    [_envNames addObject:name];
    [_dirtyEnvs addObject:name];
    [_removedEnvs removeObject:name];
    for (NSString *alias in _aliases) _values[Key(name, alias)] = @"";
    [self pushToGrid];
}

- (void)envGrid:(OS9EnvGrid *)g deleteEnv:(NSString *)env {
    if ([env isEqualToString:GlobalEnvName()]) return;   // reserved base
    NSInteger r = [OS9Dialog confirmWithTitle:StrDlgDeleteEnv
                                      message:[NSString stringWithFormat:StrFmtConfirmDeleteEnv, env]
                                      buttons:@[ StrCancel, StrDelete ]
                                defaultButton:1 cancelButton:0 icon:OS9AlertNone
                                       parent:_grid.window];
    if (r != 1) return;
    for (NSString *alias in _aliases) [_values removeObjectForKey:Key(env, alias)];
    [_envNames removeObject:env];
    [_dirtyEnvs removeObject:env];
    [_unreadableEnvs removeObject:env];   // deleted on purpose: an env added under this name later is a new file
    [_removedEnvs addObject:env];
    if (_sessionRepo && _sessionRepo->getActiveEnv() == std::string(env.UTF8String))
        _sessionRepo->setActiveEnv("");   // deleted the active env -> none selected
    [self pushToGrid];
}

- (void)envGrid:(OS9EnvGrid *)g addAliasNamed:(NSString *)name {
    name = [name uppercaseString];                       // variables always stored UPPER
    if (!name.length || [_aliases containsObject:name]) return;
    [_aliases addObject:name];
    for (NSString *env in _envNames) { _values[Key(env, name)] = @""; [_dirtyEnvs addObject:env]; }
    [self pushToGrid];
}

- (void)envGrid:(OS9EnvGrid *)g deleteAlias:(NSString *)alias {
    NSInteger r = [OS9Dialog confirmWithTitle:StrDlgDeleteAlias
                                      message:[NSString stringWithFormat:StrFmtConfirmDeleteAlias, alias]
                                      buttons:@[ StrCancel, StrDelete ]
                                defaultButton:1 cancelButton:0 icon:OS9AlertNone
                                       parent:_grid.window];
    if (r != 1) return;
    for (NSString *env in _envNames) { [_values removeObjectForKey:Key(env, alias)]; [_dirtyEnvs addObject:env]; }
    [_aliases removeObject:alias];
    [_secretAliases removeObject:alias];
    [self pushToGrid];
}

#pragma mark helpers

- (void)errorDialog:(NSString *)msg {
    [OS9Dialog confirmWithTitle:StrDlgInvalidTitle message:msg
                        buttons:@[ StrOK ] defaultButton:0 cancelButton:-1
                           icon:OS9AlertStop parent:_grid.window];
}

// Renaming an alias does NOT auto-fix {{old}} in saved requests -> warn.
- (void)warnVarRename:(NSString *)oldAlias {
    [self showToast:[NSString stringWithFormat:StrFmtVarRenamed, oldAlias] kind:0];
}

- (void)showToast:(NSString *)msg kind:(NSInteger)kind {
    NSWindow *win = _grid.window;
    if (!win) return;
    NSView *cv = win.contentView;
    // Cap the toast stack — drop any existing toast before adding a new one (rapid alias renames must
    // not pile up dozens of overlapping subviews).
    for (NSView *sub in [cv.subviews copy])
        if ([sub isKindOfClass:[OS9Toast class]]) [sub removeFromSuperview];
    OS9Toast *t = [[OS9Toast alloc] initWithMessage:msg kind:kind];
    NSSize sz = [OS9Toast sizeForMessage:msg];
    t.frame = NSMakeRect((cv.bounds.size.width - sz.width) / 2, 31, sz.width, sz.height);   // below title bar
    t.autoresizingMask = NSViewMinXMargin | NSViewMaxXMargin | NSViewMaxYMargin;
    __weak OS9Toast *wt = t;
    t.onClose = ^{ [wt removeFromSuperview]; };
    [cv addSubview:t];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [wt removeFromSuperview];
    });
}

@end
