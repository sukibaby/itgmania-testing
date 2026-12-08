local Noteskin = ... or {}

local OldRedir = Noteskin.Redir
Noteskin.Redir = function(sButton, sElement)
	sButton, sElement = OldRedir(sButton, sElement)
	if sElement == "Roll Body Active" or sElement == "Roll Body Inactive" or sElement == "Roll Tail Inactive" or sElement == "Roll Tail Active" then
		sElement = "Hold Body Active"
	end
	return sButton, sElement
end

return Noteskin
