DT.Blueprint('dtsb_nuke', {base = 'ueb2305', set = {AI = {InitialAutoMode = false}}})

local C = 'test_silo_blocks.cpp: '

DT.Scene({name = 'sb01-blocks', budget = 40,
    case = C .. 'GiveNukeSiloAmmo(blocks, true) sets the missile\'s done blocks, not ammo',
    units = {{'u', 'dtsb_nuke', 1, 0, 0}},
    steps = {
        {'run', function(S)
            S.brain:GiveStorage('MASS', 1000000)
            S.brain:GiveResource('MASS', 1000000)
            S.brain:GiveStorage('ENERGY', 100000000)
            S.brain:GiveResource('ENERGY', 100000000)
            IssueSiloBuildNuke({S:u('u')})
        end},
        {'till', function(S) return S:u('u'):GetMissileInfo().nukeSiloBuildCount == 1 end, 3, as = 'queued'},
        {'run', function(S) S:u('u'):GiveNukeSiloAmmo(1050, true) end},
        {'check', 'ammo', function(S) return S:u('u'):GetNukeSiloAmmoCount() end, {eq = 0}},
        {'till', function(S) return S:u('u'):IsUnitState('SiloBuildingAmmo') end, 3, as = 'starts'},
        {'wait', 1},
        {'check', 'progress', function(S) return S:u('u'):GetWorkProgress() end, {near = 0.35, tol = 1 / 3000}},
        {'run', function(S) S:u('u'):GiveNukeSiloAmmo(1500, true) end},
        {'wait', 1},
        {'check', 'progress.set', function(S) return S:u('u'):GetWorkProgress() end, {near = 0.5, tol = 2 / 3000}},
        {'check', 'ammo.set', function(S) return S:u('u'):GetNukeSiloAmmoCount() end, {eq = 0}},
        {'run', function(S) S:u('u'):GiveNukeSiloAmmo(2) end},
        {'check', 'ammo.given', function(S) return S:u('u'):GetNukeSiloAmmoCount() end, {eq = 2}},
    }})
